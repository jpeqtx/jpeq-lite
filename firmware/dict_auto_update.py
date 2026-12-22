#!/usr/bin/env python3
"""Dictionary auto-update pipeline for JPEQ Lite (2026-12-20).

Unknown/unsupported content flows in Japanese (or code form when no
Japanese name exists) and is recorded.  This tool closes the loop
without putting unverified machine translation into production:

  collect  Scan transferred device logs for unknown occurrences
           (Japanese text in a sent line, "(code N)", "UNK ... (code:)")
           and merge them into a registry JSON (first/last seen,
           count, route, category, sent line).  Run hourly on the
           old JPEQ PC by systemd user timer.
  present  Present a kind/place-name candidate to YNGMT by mail
           BEFORE registration (2026-12-20 instruction).  The mail
           carries Japanese original/code, proposed English,
           category, source, and occurrence record.  Status moves
           pending -> candidate_presented only when the mail was
           actually sent; otherwise the mail text is written to a
           file and the status stays pending.
  approve  Record YNGMT approval: candidate_presented -> approved.
  reject   Record rejection: candidate_presented -> rejected.
  apply    Register ONLY approved, verified candidates with a
           source into a dictionary JSON, then mark them
           registered.  There is no registration path without
           presentation by mail and YNGMT approval.  A timestamped
           backup is kept; the caller then recompiles, tests, and
           deploys by dictionary OTA, keeping rollback material.

Candidate lifecycle: pending -> candidate_presented -> approved ->
registered, or candidate_presented -> rejected.
Mail sending uses SMTP settings from environment variables
JPEQ_DICT_SMTP_HOST/PORT/USER/PASSWORD/FROM and
JPEQ_DICT_MAIL_TO; any field not set in the environment falls
back to the existing JPEQ config.json
(/home/yngmt/Documents/python/JPEQ/data/config.json, overridable
with JPEQ_DICT_SMTP_CONFIG) keys ALERT_SMTP_HOST/PORT/USER/
PASSWORD/FROM and ALERT_MAIL_TO.  Credentials are never printed
or recorded.  "smtp-check" verifies connect/STARTTLS/login
without sending any mail.

Translation candidates themselves are produced outside this tool
(dictionary work / verified sources); nothing here invents a
translation.
"""
import argparse
import json
import re
import os
import shutil
import smtplib
import sys
from datetime import datetime, timezone
from email.message import EmailMessage
from pathlib import Path

JP_RE = re.compile(r"[぀-ヿ㐀-䶿一-鿿豈-﫿＀-￯]")
CODE_RE = re.compile(r"\(code:? ?(\d+)\)")
UNK_RE = re.compile(r"UNK [A-Z ]*\(code:(\d+)\)")
TS_RE = re.compile(r"^(\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2})")
# Persisted [tx] form: "[tx] prio=.. .. lora=OK mqtt=Q
# discord=Q <text>".  The old pattern stopped at the first of
# lora=/mqtt=/discord=, leaving "mqtt=Q discord=Q " glued to
# the text and registering the same unknown under a second
# key (2026-12-22 audit).
TX_RE = re.compile(
    r"\[tx\].*?lora=\S+ mqtt=\S+ discord=\S+ (.*)$|"
    r"\[tx\].*?lora=OK (.*)$")
TX_GARBAGE_RE = re.compile(
    r"^(?:mqtt=\S+ discord=\S+ |discord=\S+ )")


def unknown_kind(line):
    if "Japanese original" in line:
        return None
    if UNK_RE.search(line):
        return "unk_code"
    if CODE_RE.search(line):
        return "code"
    if JP_RE.search(line):
        return "japanese"
    return None


UNKNOWN_RE = re.compile(
    r"\[unknown\] (衛星 MT(43|44) (?:Dc(\d+)|provider(\d+))|"
    r"JPEQ\(インターネット側\)) (.*)$")
UNKNOWN_RAW_RE = re.compile(r"\[unknown-raw\] .* raw=(\$QZQSM,\S+)")
JP_RUN_RE = re.compile(r"[぀-ヿ㐀-䶿一-鿿豈-﫿＀-￯][぀-ヿ㐀-䶿一-鿿豈-﫿＀-￯ ]*")


def _canonical_line(line):
    """Strip legacy registration artefacts from a stored line:
    the "[tx]" status prefix the old TX_RE left behind, or a
    whole timestamped log line stored verbatim."""
    line = (line or "").strip()
    um = UNKNOWN_RE.search(line)
    if um:
        return um.group(5).strip()
    tm = TX_RE.search(line)
    if tm:
        return (tm.group(1) or tm.group(2) or "").strip()
    return TX_GARBAGE_RE.sub("", line).strip()


_STATUS_RANK = {"pending": 0, "candidate_presented": 1,
                "approved": 2, "rejected": 2, "registered": 3}


def _normalize_registry(registry):
    """Merge legacy duplicate entries (same unknown registered
    under [unknown] / [tx]-garbage / whole-line forms) into one
    canonical entry, keeping the most advanced lifecycle
    status and any recorded raw frame / proposal.  Counts are
    recomputed from occurrence ids by collect(); a legacy
    entry with no occurrence ids gets its count recomputed
    from the logs still present, which corrects the inflated
    hourly-rescan counts (2026-12-22 audit)."""
    out = {}
    for entry in registry.values():
        if not isinstance(entry, dict):
            continue
        line = _canonical_line(entry.get("line", ""))
        kind = entry.get("kind") or unknown_kind(line)
        if not line or not kind:
            continue
        key = kind + "|" + line
        cur = out.get(key)
        if cur is None:
            cur = dict(entry)
            cur["kind"] = kind
            cur["line"] = line
            cur["category"] = entry.get("category") or ""
            cur["occurrences"] = list(entry.get("occurrences") or [])
            out[key] = cur
            continue
        if _STATUS_RANK.get(entry.get("status", "pending"), 0) > \
                _STATUS_RANK.get(cur.get("status", "pending"), 0):
            cur["status"] = entry.get("status")
        for field in ("raw_frame", "proposed_en", "category"):
            if not cur.get(field) and entry.get(field):
                cur[field] = entry[field]
        if entry.get("route") == "satellite":
            cur["route"] = "satellite"
        for occ in entry.get("occurrences") or []:
            if occ not in cur["occurrences"]:
                cur["occurrences"].append(occ)
        for field, pick in (("first_seen", min), ("last_seen", max)):
            vals = [v for v in (cur.get(field), entry.get(field)) if v]
            if vals:
                cur[field] = pick(vals)
    return out


def _ts_seconds(ts):
    try:
        return int(datetime.strptime(
            ts, "%Y-%m-%d %H:%M:%S").replace(
                tzinfo=timezone.utc).timestamp())
    except Exception:
        return None


def collect(log_dir, registry_path):
    """Merge unknown occurrences from device logs into the
    registry.  Idempotent (2026-12-22 audit): every occurrence
    is identified by (timestamp, source form) and recorded in
    the entry, so rescanning the same logs hourly changes
    nothing -- counts no longer inflate.  A [tx] line is the
    sent copy of the same event an [unknown] line records;
    when an [unknown] occurrence of the same line exists
    within 10 minutes, the [tx] copy is not counted again.
    Route/category come from the [unknown] line when present
    (the [tx] form cannot tell satellite from network for
    continuation lines).  Arbitrary log lines are not
    registered: only [unknown] and [tx] forms count."""
    registry = {}
    if registry_path.exists():
        registry = json.loads(registry_path.read_text(encoding="utf-8"))
    registry = _normalize_registry(registry)
    # First pass: gather occurrences.
    occurrences = []  # (key, when, source, route, category, line, kind)
    raw_frames = []   # (when, raw) in scan order
    for log in sorted(Path(log_dir).glob("*.log")):
        for raw in log.read_text(encoding="utf-8", errors="replace").splitlines():
            ts = TS_RE.match(raw)
            when = ts.group(1) if ts else ""
            rm = UNKNOWN_RAW_RE.search(raw)
            if rm:
                raw_frames.append((when, rm.group(1)))
                continue
            um = UNKNOWN_RE.search(raw)
            if um:
                line = um.group(5).strip()
                if um.group(2):
                    route = "satellite"
                    category = ("MT%s Dc%s" % (um.group(2), um.group(3))
                                if um.group(3) else
                                "MT44 provider%s" % um.group(4))
                else:
                    route = "network"
                    category = ""
                source = "unknown"
            else:
                m = TX_RE.search(raw)
                if not m:
                    continue
                line = (m.group(1) or m.group(2) or "").strip()
                route = "satellite" if "[DCR]" in line else "network"
                category = ""
                source = "tx"
            kind = unknown_kind(line)
            if not kind:
                continue
            occurrences.append((kind + "|" + line, when, source,
                                route, category, line, kind))
    unknown_times = {}
    for key, when, source, *_ in occurrences:
        if source == "unknown":
            sec = _ts_seconds(when)
            if sec is not None:
                unknown_times.setdefault(key, []).append(sec)
    seen_new = 0
    touched = set()
    for key, when, source, route, category, line, kind in occurrences:
        if source == "tx":
            sec = _ts_seconds(when)
            if sec is not None and any(
                    abs(sec - u) <= 600
                    for u in unknown_times.get(key, [])):
                continue  # sent copy of a recorded occurrence
        occ_id = when + "|" + source
        entry = registry.get(key)
        if entry is None:
            entry = {
                "kind": kind,
                "route": route,
                "category": category,
                "line": line,
                "codes": sorted(set(CODE_RE.findall(line))),
                "japanese_original": " ".join(
                    s.strip() for s in JP_RUN_RE.findall(line)
                    if s.strip()),
                "proposed_en": "",
                "raw_frame": "",
                "first_seen": when,
                "last_seen": when,
                "count": 0,
                "occurrences": [],
                "status": "pending",
            }
            registry[key] = entry
            seen_new += 1
        if occ_id not in entry["occurrences"]:
            entry["occurrences"].append(occ_id)
        if source == "unknown":
            # Explicit route/category beats the [tx] guess.
            entry["route"] = route
            if category:
                entry["category"] = category
        elif category and not entry.get("category"):
            entry["category"] = category
        if when:
            if not entry.get("first_seen") or when < entry["first_seen"]:
                entry["first_seen"] = when
            if when > entry.get("last_seen", ""):
                entry["last_seen"] = when
        touched.add(key)
    # Raw frames follow their [unknown] line in the log; attach
    # each to the entry whose occurrence shares its timestamp.
    by_when = {}
    for key, when, source, *_ in occurrences:
        if source == "unknown":
            by_when.setdefault(when, key)
    for when, raw_frame in raw_frames:
        key = by_when.get(when)
        if key and key in registry:
            registry[key]["raw_frame"] = raw_frame
    for key, entry in registry.items():
        entry["occurrences"] = sorted(set(entry["occurrences"]))[-5000:]
        # Count from occurrence ids for entries this scan saw
        # (corrects legacy inflated counts) or that already
        # carry ids; a legacy entry absent from the retained
        # logs keeps its recorded count rather than zeroing.
        if key in touched or entry["occurrences"]:
            entry["count"] = len(entry["occurrences"])
        if entry.get("category") is None:
            entry["category"] = ""
    registry_path.parent.mkdir(parents=True, exist_ok=True)
    registry_path.write_text(
        json.dumps(registry, ensure_ascii=False, indent=1, sort_keys=True),
        encoding="utf-8",
    )
    return len(registry), seen_new


STATUSES = ("pending", "candidate_presented", "approved",
            "registered", "rejected")


def load_candidates(path):
    return json.loads(Path(path).read_text(encoding="utf-8"))


def save_candidates(path, candidates):
    Path(path).write_text(
        json.dumps(candidates, ensure_ascii=False, indent=1),
        encoding="utf-8")


def candidate_mail(cand):
    occ = cand.get("occurrence") or {}
    subject = ("[JPEQ Lite辞書候補] "
               f"{cand.get('section')}/{cand.get('key')} -> "
               f"{cand.get('en')}")
    body = "\n".join([
        "JPEQ Lite辞書登録候補の提示です。承認いただいた場合のみ登録いたします。",
        "",
        f"日本語原文／コード: {cand.get('ja') or cand.get('key')}",
        f"提案英語: {cand.get('en')}",
        f"カテゴリ: {cand.get('category') or cand.get('section')}",
        f"辞書区分／キー: {cand.get('section')}/{cand.get('key')}",
        f"出典・根拠: {cand.get('source')}",
        "",
        "発生記録:",
        f"  時刻: {occ.get('first_seen', '')} - {occ.get('last_seen', '')}"
        f"（{occ.get('count', '')}回）",
        f"  経路: {occ.get('route', '')}",
        f"  送信文: {occ.get('line', '')}",
        "",
        "承認する場合は、その旨ご連絡ください。承認前に登録はいたしません。",
    ])
    return subject, body


DEFAULT_SMTP_CONFIG = Path(
    "/home/yngmt/Documents/python/JPEQ/data/config.json")


def smtp_settings(env=None, config_path=None):
    """SMTP settings: environment first, existing JPEQ config.json
    (ALERT_* keys) as fallback for fields the environment lacks.
    Values are returned for use only; never log them."""
    env = os.environ if env is None else env
    cfg = {}
    path = Path(config_path or env.get("JPEQ_DICT_SMTP_CONFIG")
                or DEFAULT_SMTP_CONFIG)
    try:
        loaded = json.loads(path.read_text(encoding="utf-8"))
        if isinstance(loaded, dict):
            cfg = loaded
    except Exception:
        cfg = {}

    def pick(env_key, cfg_key, default=""):
        val = env.get(env_key)
        if val:
            return val
        val = cfg.get(cfg_key)
        return val if val not in (None, "") else default

    user = pick("JPEQ_DICT_SMTP_USER", "ALERT_SMTP_USER")
    return {
        "host": pick("JPEQ_DICT_SMTP_HOST", "ALERT_SMTP_HOST"),
        "port": pick("JPEQ_DICT_SMTP_PORT", "ALERT_SMTP_PORT", 465),
        "user": user,
        "password": pick("JPEQ_DICT_SMTP_PASSWORD",
                         "ALERT_SMTP_PASSWORD"),
        "from": pick("JPEQ_DICT_SMTP_FROM", "ALERT_SMTP_FROM", user),
        "to": pick("JPEQ_DICT_MAIL_TO", "ALERT_MAIL_TO",
                   "jpeqtx@gmail.com"),
    }


def _smtp_connect(settings):
    """Connect, STARTTLS when offered (non-465), and log in.
    Port 465 uses implicit SSL, matching the existing JPEQ mail
    path.  Returns the connected SMTP object."""
    host = settings["host"]
    port = int(settings["port"])
    if port == 465:
        smtp = smtplib.SMTP_SSL(host, port, timeout=30)
    else:
        smtp = smtplib.SMTP(host, port, timeout=30)
        smtp.ehlo()
        if smtp.has_extn("starttls"):
            smtp.starttls()
            smtp.ehlo()
    if settings["user"]:
        smtp.login(settings["user"], settings["password"])
    return smtp


def check_smtp(settings=None):
    """Verify connect/STARTTLS/login WITHOUT sending mail.
    Returns (ok, detail); detail never carries credentials."""
    settings = settings or smtp_settings()
    if not settings["host"] or not settings["user"] \
            or not settings["password"]:
        return False, "SMTP settings incomplete (env and config)"
    try:
        with _smtp_connect(settings) as smtp:
            smtp.noop()
    except Exception as exc:  # detail without credentials
        return False, f"SMTP check failed: {type(exc).__name__}"
    return True, (f"SMTP connect+login OK "
                  f"(port {int(settings['port'])}, no mail sent)")


def send_mail(subject, body, sender=None):
    """Send via SMTP settings (env, else existing JPEQ config).
    Returns (ok, detail)."""
    if sender is not None:
        return sender(subject, body)
    settings = smtp_settings()
    if not settings["host"] or not settings["user"] \
            or not settings["password"] or not settings["from"]:
        return False, "SMTP settings not configured"
    msg = EmailMessage()
    msg["Subject"] = subject
    msg["From"] = settings["from"]
    msg["To"] = settings["to"]
    msg.set_content(body)
    try:
        with _smtp_connect(settings) as smtp:
            smtp.send_message(msg)
    except Exception as exc:  # detail without credentials
        return False, f"SMTP send failed: {type(exc).__name__}"
    return True, f"sent to {settings['to']}"


def present_candidates(candidates_path, mail_dir, sender=None):
    candidates = load_candidates(candidates_path)
    results = []
    Path(mail_dir).mkdir(parents=True, exist_ok=True)
    for cand in candidates:
        if cand.get("status", "pending") != "pending":
            continue
        subject, body = candidate_mail(cand)
        mail_file = Path(mail_dir) / (
            f"{cand.get('section')}-{cand.get('key')}.txt")
        mail_file.write_text(f"Subject: {subject}\n\n{body}\n",
                             encoding="utf-8")
        ok, detail = send_mail(subject, body, sender=sender)
        if ok:
            cand["status"] = "candidate_presented"
            cand["presented_at"] = datetime.now(
                timezone.utc).isoformat()
            cand["mail_subject"] = subject
        results.append((cand.get("section"), cand.get("key"),
                        ok, detail, str(mail_file)))
    save_candidates(candidates_path, candidates)
    return results


def decide_candidate(candidates_path, section, key, approve,
                     decided_by="YNGMT"):
    candidates = load_candidates(candidates_path)
    for cand in candidates:
        if cand.get("section") == section and cand.get("key") == key:
            if cand.get("status") != "candidate_presented":
                return False, (f"status is {cand.get('status')}, "
                               "not candidate_presented")
            cand["status"] = "approved" if approve else "rejected"
            cand["decided_by"] = decided_by
            cand["decided_at"] = datetime.now(timezone.utc).isoformat()
            save_candidates(candidates_path, candidates)
            return True, cand["status"]
    return False, "candidate not found"



def apply_candidates(candidates_path, dict_path):
    candidates = json.loads(Path(candidates_path).read_text(encoding="utf-8"))
    data = json.loads(Path(dict_path).read_text(encoding="utf-8"))
    registered, refused = [], []
    for cand in candidates:
        section, key = cand.get("section"), cand.get("key")
        en, source = cand.get("en"), cand.get("source")
        if cand.get("status") != "approved":
            refused.append((section, key,
                            "not approved by YNGMT "
                            f"(status={cand.get('status', 'pending')})"))
            continue
        if not cand.get("verified") or not source:
            refused.append((section, key, "unverified or no source"))
            continue
        if not section or not key or not en or JP_RE.search(en):
            refused.append((section, key, "missing field or Japanese en"))
            continue
        sec = data.setdefault(section, {})
        if not isinstance(sec, dict):
            refused.append((section, key, "section is not a table"))
            continue
        before = sec.get(key)
        entry = {"en": en, "source": source}
        if cand.get("ja"):
            entry["ja"] = cand["ja"]
        if isinstance(before, dict):
            entry = {**before, **entry}
        sec[key] = entry
        cand["status"] = "registered"
        cand["registered_at"] = datetime.now(timezone.utc).isoformat()
        registered.append((section, key, before, en, source))
    if registered:
        stamp = datetime.now(timezone.utc).strftime("%Y%m%d-%H%M%S")
        shutil.copy2(dict_path, str(dict_path) + f".bak-{stamp}")
        Path(dict_path).write_text(
            json.dumps(data, ensure_ascii=False, indent=1), encoding="utf-8"
        )
    if registered:
        save_candidates(candidates_path, candidates)
    return registered, refused


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__)
    sub = ap.add_subparsers(dest="cmd", required=True)
    c = sub.add_parser("collect")
    c.add_argument("--logs", required=True)
    c.add_argument("--registry", required=True)
    pr = sub.add_parser("present")
    pr.add_argument("--candidates", required=True)
    pr.add_argument("--mail-dir", required=True)
    for name in ("approve", "reject"):
        d = sub.add_parser(name)
        d.add_argument("--candidates", required=True)
        d.add_argument("--section", required=True)
        d.add_argument("--key", required=True)
    a = sub.add_parser("apply")
    a.add_argument("--candidates", required=True)
    a.add_argument("--dict", required=True)
    sub.add_parser("smtp-check")
    args = ap.parse_args(argv)
    if args.cmd == "smtp-check":
        ok, detail = check_smtp()
        print(detail)
        return 0 if ok else 1
    if args.cmd == "collect":
        total, new = collect(args.logs, Path(args.registry))
        print(f"registry: {total} entries, {new} new")
        return 0
    if args.cmd == "present":
        for section, key, ok, detail, mail_file in present_candidates(
                args.candidates, args.mail_dir):
            print(f"{'PRESENTED' if ok else 'NOT SENT'} "
                  f"{section}/{key}: {detail} (mail text: {mail_file})")
        return 0
    if args.cmd in ("approve", "reject"):
        ok, detail = decide_candidate(args.candidates, args.section,
                                      args.key, args.cmd == "approve")
        print(f"{args.section}/{args.key}: {detail}")
        return 0 if ok else 1
    registered, refused = apply_candidates(args.candidates, args.dict)
    for section, key, before, en, source in registered:
        print(f"REGISTERED {section}/{key}: {before!r} -> {en!r} ({source})")
    for section, key, why in refused:
        print(f"REFUSED {section}/{key}: {why}")
    print(f"registered {len(registered)}, refused {len(refused)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())

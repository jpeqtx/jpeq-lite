#!/usr/bin/env python3
"""Python-side EEW latency reference for JPEQ Lite acceptance comparison.

Measures the Python JPEQ EEW processing core on this host, using the
REAL functions extracted by AST from local code copies (no GUI, no
network, no radio, no production host contact):

  v3.9  ~/workspace/jpeq/dm-ack-fix/jpeq_tx_yakitama_39.py
        Config, epicenter_en (+helpers), passes_eew_filter,
        split_message, wolfx_to_internal_eew, _max_predicted_scale,
        _OrderedSet, handle_eew, PrioritySendItem, UnifiedSendQueue,
        TxSystem.send_text / _is_recent_duplicate / _categorize_text /
        _get_normal_priority / _send_discord / _send_text_internal
  v4.0  ~/workspace/jpeq/logic-completeness-2026-12-13/jpeq_tx_yakitama_40.py
        guard_english_text (+contains_japanese), and the v4.0
        send_text / _send_discord / _send_text_internal variants
        (pre-send Japanese guard), PrioritySendItem (allow_japanese)

Dictionary: local jpeq_dict.json copy (read-only), loaded the same way
_load_dict() merges it.  _register_unknown is stubbed to a counter so
the bench can never write the dictionary or start its save timer; the
bench asserts it is never called (both hypocenter names are in dict).

What is NOT measured (excluded by construction):
  network/WebSocket delivery, TLS, asyncio scheduling, Tkinter GUI,
  log file I/O (logger has a NullHandler; an INFO-level variant bounds
  formatting cost only), Discord HTTP (queue put only), the Meshtastic
  Python library sendText() call and everything after it (serial/USB
  to the node, node firmware queueing, CAD, airtime), MQTT publish.
_send_text_internal is run with lora_iface=None and mqtt=None, i.e. up
to the exact point where sendText() would be called.

Synthetic inputs (same events as Lite):
  A "eewtest"      code 562, 千葉県北西部, M5.0, D50km, 35.7/139.9,
                   area 千葉県 scaleFrom 40 scaleTo 45 (maxScale 45)
  B "latency_bench" 千葉県北東部, M6.1, D40km, 35.6/140.1,
                   areas 千葉県 50/50, 茨城県 45/45, 東京都 40/40

Usage: python3 python_eew_latency_bench.py [iterations] [--json out.json]
"""
from __future__ import annotations

import ast
import functools
import hashlib
import heapq
import json
import logging
import os
import platform
import queue
import re
import statistics
import sys
import threading
import time
import types
from pathlib import Path
from typing import Any, Callable

HOME = Path.home()
V39 = HOME / "workspace/jpeq/dm-ack-fix/jpeq_tx_yakitama_39.py"
V40 = HOME / "workspace/jpeq/logic-completeness-2026-12-13/jpeq_tx_yakitama_40.py"
DICT_JSON = HOME / "workspace/jpeq/logic-completeness-2026-12-13/jpeq_dict.json"

# ---------------------------------------------------------------- AST load

def _parse(path: Path) -> ast.Module:
    return ast.parse(path.read_text(encoding="utf-8-sig"), filename=str(path))


def _extract(tree: ast.Module, names: set[str], ns: dict) -> dict[str, int]:
    """Exec selected top-level defs/classes/assignments into ns.

    Returns {name: lineno} for the report.  Decorators are kept
    (epicenter_en keeps its real lru_cache)."""
    found: dict[str, int] = {}
    nodes = []
    for node in tree.body:
        if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef, ast.ClassDef)):
            if node.name in names:
                nodes.append(node)
                found[node.name] = node.lineno
        elif isinstance(node, (ast.Assign, ast.AnnAssign)):
            targets = node.targets if isinstance(node, ast.Assign) else [node.target]
            for t in targets:
                if isinstance(t, ast.Name) and t.id in names:
                    nodes.append(node)
                    found[t.id] = node.lineno
    missing = names - set(found)
    if missing:
        raise RuntimeError(f"AST extract missing: {sorted(missing)}")
    mod = ast.Module(body=nodes, type_ignores=[])
    ast.fix_missing_locations(mod)
    exec(compile(mod, "<ast-extract>", "exec"), ns)
    return found


def _extract_methods(tree: ast.Module, class_name: str, names: set[str],
                     ns: dict) -> dict[str, int]:
    for node in tree.body:
        if isinstance(node, ast.ClassDef) and node.name == class_name:
            picked, found = [], {}
            for sub in node.body:
                if isinstance(sub, ast.FunctionDef) and sub.name in names:
                    found[sub.name] = sub.lineno
                    # drop @staticmethod etc.: bind manually instead
                    picked.append(ast.FunctionDef(
                        name=sub.name, args=sub.args, body=sub.body,
                        decorator_list=[], returns=sub.returns,
                        type_comment=None))
            missing = names - set(found)
            if missing:
                raise RuntimeError(f"{class_name} methods missing: {sorted(missing)}")
            mod = ast.Module(body=picked, type_ignores=[])
            ast.fix_missing_locations(mod)
            exec(compile(mod, f"<ast-{class_name}>", "exec"), ns)
            return found
    raise RuntimeError(f"class {class_name} not found")


def build_namespace() -> tuple[dict, dict]:
    """One namespace holding the real v3.9 code + v4.0 guard variants."""
    log = logging.getLogger("jpeq_bench")
    log.handlers = [logging.NullHandler()]
    log.propagate = False
    log.setLevel(logging.WARNING)  # production level unknown; INFO variant below

    unknown_calls: list[str] = []
    ns: dict[str, Any] = {
        "__name__": "jpeq_bench_extract",
        "__file__": str(V39),
        "Any": Any, "Callable": Callable, "Path": Path,
        "functools": functools, "hashlib": hashlib, "heapq": heapq,
        "json": json, "logging": logging, "os": os, "queue": queue,
        "re": re, "threading": threading, "time": time,
        "log": log,
        # stub: never write dict / start save timer from a bench
        "_register_unknown": lambda name: unknown_calls.append(name),
        "_unknown_calls": unknown_calls,
    }
    lines: dict[str, dict[str, int]] = {}
    t39 = _parse(V39)
    lines["v39"] = _extract(t39, {
        "Config", "_dict", "_dict_lock", "_pref_code_to_en",
        "_FACILITY_SUFFIXES", "_PREF_SHORTHAND", "_WOLFX_INTENSITY_MAP",
        "_MAX_EEW_IDS",
        "_remove_facility_suffix", "_expand_pref_shorthand", "pref_en",
        "_apply_suffix_rules", "epicenter_en", "town_to_romaji",
        "_resolve_local_prefs", "passes_eew_filter", "split_message",
        "wolfx_to_internal_eew", "_max_predicted_scale", "_OrderedSet",
        "handle_eew", "PrioritySendItem", "UnifiedSendQueue",
    }, ns)
    ns["config"] = ns["Config"]  # production: config = Config (the class)
    # Discord enqueue is on the EEW path; webhook URL only gates the
    # early return.  Placeholder value, never contacted (no worker).
    ns["config"].ENABLE_DISCORD = True
    ns["config"].DISCORD_WEBHOOK_URL = "https://example.invalid/bench"

    # dictionary: same merge as _load_dict(), read-only
    loaded = json.loads(DICT_JSON.read_text(encoding="utf-8"))
    d = ns["_dict"]
    for sec in d:
        if sec == "volcano_warning_types":
            merged = dict(d[sec]); merged.update(loaded.get(sec, {}))
            d[sec] = merged
        else:
            d[sec] = loaded.get(sec, {})
    ns["_pref_code_to_en"] = {code: en for en, code in d["pref_code"].items()}
    ns["epicenter_en"].cache_clear()
    ns["town_to_romaji"].cache_clear()

    lines["v39_tx"] = _extract_methods(t39, "TxSystem", {
        "send_text", "_is_recent_duplicate", "_categorize_text",
        "_get_normal_priority", "_send_discord", "_send_text_internal",
    }, ns)
    # keep v3.9 originals before v4.0 variants overwrite the names
    for name in ("send_text", "_send_discord", "_send_text_internal",
                 "PrioritySendItem"):
        ns[name + "_v39"] = ns[name]

    t40 = _parse(V40)
    lines["v40"] = _extract(t40, {
        "_JAPANESE_RE", "UNTRANSLATED_MARKER", "_JAPANESE_ORIGINAL_MARKER",
        "contains_japanese", "guard_english_text", "PrioritySendItem",
    }, ns)
    lines["v40_tx"] = _extract_methods(t40, "TxSystem", {
        "send_text", "_send_discord", "_send_text_internal",
    }, ns)
    for name in ("send_text", "_send_discord", "_send_text_internal",
                 "PrioritySendItem"):
        ns[name + "_v40"] = ns[name]
    return ns, lines


# ---------------------------------------------------------------- harness

class Harness:
    """Minimal TxSystem stand-in carrying only the attrs the real
    extracted methods touch.  _ui_log is a no-op: production _ui_log
    also formats into log handlers / GUI callback (excluded)."""

    def __init__(self, ns: dict, version: str):
        self.ns = ns
        self._send_queue = ns["UnifiedSendQueue"](
            max_size=ns["config"].MAX_SEND_QUEUE_SIZE)
        self._discord_queue: queue.Queue = queue.Queue()
        self._dedup_lock = threading.Lock()
        self._recent_sent_hashes: dict[str, float] = {}
        self._final_guard_hashes: dict[str, float] = {}
        self._tx_counters = {"eew": 0, "eq": 0, "tsunami": 0, "volcano": 0}
        self._tx_counters_lock = threading.Lock()
        self._last_test_send_time = 0.0
        self.lora_iface = None   # <- sendText() point: not measured
        self.mqtt = None
        sfx = "_v39" if version == "v39" else "_v40"
        self.send_text = types.MethodType(ns["send_text" + sfx], self)
        self._send_discord = types.MethodType(ns["_send_discord" + sfx], self)
        self._send_text_internal = types.MethodType(
            ns["_send_text_internal" + sfx], self)
        self._is_recent_duplicate = types.MethodType(
            ns["_is_recent_duplicate"], self)
        self._categorize_text = ns["_categorize_text"]        # static
        self._get_normal_priority = ns["_get_normal_priority"]  # static
        # extracted methods resolve PrioritySendItem in ns at call time;
        # point it at the matching version's class
        ns["PrioritySendItem"] = ns["PrioritySendItem" + sfx]

    def _ui_log(self, level: str, message: str) -> None:
        pass

    def reset_between_iters(self) -> None:
        """Undo dedup/final-guard/queue state so the same synthetic EEW
        can be re-sent.  Runs OUTSIDE the timed region; production
        state at EEW arrival is likewise 'not a duplicate'."""
        self._recent_sent_hashes.clear()
        self._final_guard_hashes.clear()
        while not self._send_queue.empty():
            self._send_queue.get()
        while not self._discord_queue.empty():
            self._discord_queue.get_nowait()


def fresh_state(ns: dict) -> dict:
    return {
        "eew_processed_ids": ns["_OrderedSet"](),
        "eew_seen_eids": ns["_OrderedSet"](),
        "eew_sent_ids": ns["_OrderedSet"](),
        "eew_last_msg": {}, "eew_last_sent": {},
        "eew_serial_counter": {}, "eew_throttle_timers": {},
        "eew_lock": False,
    }


def reset_state(state: dict, eid: str) -> None:
    state["eew_processed_ids"].discard(f"{eid}:0001")
    state["eew_seen_eids"].discard(eid)
    state["eew_sent_ids"].discard(eid)
    state["eew_last_msg"].pop(eid, None)
    state["eew_last_sent"].pop(eid, None)


# ---------------------------------------------------------------- inputs

def p2p_payload(event: str) -> dict:
    if event == "eewtest":
        return {
            "code": 562, "_id": "bench-eewtest", "serial": 1,
            "isCancel": False,
            "earthquake": {
                "hypocenter": {"name": "千葉県北西部", "magnitude": 5.0,
                               "depth": 50, "latitude": 35.7,
                               "longitude": 139.9},
                "origin_time": "2026/12/13 21:22",
            },
            "areas": [{"name": "千葉県", "scaleFrom": 40, "scaleTo": 45}],
        }
    return {  # latency_bench.cpp event
        "code": 562, "_id": "bench-latency", "serial": 1,
        "isCancel": False,
        "earthquake": {
            "hypocenter": {"name": "千葉県北東部", "magnitude": 6.1,
                           "depth": 40, "latitude": 35.6,
                           "longitude": 140.1},
            "origin_time": "2026/12/13 05:52",
        },
        "areas": [{"name": "千葉県", "scaleFrom": 50, "scaleTo": 50},
                  {"name": "茨城県", "scaleFrom": 45, "scaleTo": 45},
                  {"name": "東京都", "scaleFrom": 40, "scaleTo": 40}],
    }


WOLFX_RAW = {  # eewtest event in Wolfx jma_eew shape
    "type": "jma_eew", "isWarn": True, "isCancel": False,
    "Hypocenter": "千葉県北西部", "Magunitude": 5.0,
    "MaxIntensity": "5-", "Latitude": 35.7, "Longitude": 139.9,
    "Depth": 50, "EventID": "bench-eewtest", "Serial": 1,
    "OriginTime": "2026/12/13 21:22:00",
}


# ---------------------------------------------------------------- timing

def stats(samples_ns: list[int]) -> dict:
    us = sorted(s / 1000.0 for s in samples_ns)
    n = len(us)
    return {
        "n": n,
        "median_us": round(statistics.median(us), 2),
        "p95_us": round(us[min(n - 1, int(0.95 * n))], 2),
        "max_us": round(us[-1], 2),
        "mean_us": round(statistics.fmean(us), 2),
        "min_us": round(us[0], 2),
    }


def bench(iters: int, warmup: int, setup, body) -> dict:
    """setup() runs untimed before each iter; body() is timed once."""
    for _ in range(warmup):
        setup(); body()
    samples = []
    pc = time.perf_counter_ns
    for _ in range(iters):
        setup()
        t0 = pc(); body(); t1 = pc()
        samples.append(t1 - t0)
    return stats(samples)


def main() -> int:
    iters = int(sys.argv[1]) if len(sys.argv) > 1 and sys.argv[1].isdigit() else 20000
    warmup = min(2000, iters // 5)
    ns, lines = build_namespace()
    handle_eew = ns["handle_eew"]
    split_message = ns["split_message"]
    guard = ns["guard_english_text"]
    results: dict[str, dict] = {}
    rendered: dict[str, list[str]] = {}

    def dispatch(h: Harness, payload: dict, state: dict) -> None:
        """Mirror of TxSystem._dispatch_payload EEW branch (v3.9
        L7305-7331): lora-only send for main+map, combined Discord."""
        def eew_send_fn(msg: str) -> None:
            h.send_text(msg, urgent=True); h._send_discord(msg)
        def eew_send_lora_only(msg: str) -> None:
            h.send_text(msg, urgent=True)
        def eew_send_discord_combined(main_msg: str, map_msg: str) -> None:
            h._send_discord(main_msg + "\n" + map_msg)
        handle_eew(payload, eew_send_fn, state,
                   eew_send_lora_only=eew_send_lora_only,
                   eew_send_discord_combined=eew_send_discord_combined)

    for event in ("eewtest", "latency_bench"):
        payload = p2p_payload(event)
        eid = payload["_id"]
        raw = json.dumps(payload, ensure_ascii=False)

        # sanity: render once, capture texts
        h0 = Harness(ns, "v39"); st0 = fresh_state(ns)
        dispatch(h0, json.loads(raw), st0)
        texts = []
        while not h0._send_queue.empty():
            texts.append(h0._send_queue.get().text)
        rendered[event] = texts
        assert len(texts) == 2, texts
        main_msg, map_msg = texts
        assert split_message(main_msg) == [main_msg]

        # 1. JSON parse (P2PQuake raw -> payload dict)
        results[f"{event}/json_parse_p2p"] = bench(
            iters, warmup, lambda: None, lambda: json.loads(raw))

        # 2. render only: handle_eew with capture send_fn (no queue)
        st = fresh_state(ns); sink: list[str] = []
        def render_setup(st=st, eid=eid, sink=sink):
            reset_state(st, eid); sink.clear()
        results[f"{event}/render_handle_eew_capture"] = bench(
            iters, warmup, render_setup,
            lambda: handle_eew(json.loads(raw), sink.append, st,
                               eew_send_lora_only=sink.append,
                               eew_send_discord_combined=lambda a, b: None))
        # NOTE: render stage above includes json.loads; pure-render is
        # derived in the report, and total_core measures the real sum.

        # 2b. render only, payload pre-parsed (fresh copy per iter via
        #     dict() shallow copies made in setup, untimed)
        holder: dict[str, Any] = {}
        def render2_setup(st=st, eid=eid, sink=sink, holder=holder, payload=payload):
            reset_state(st, eid); sink.clear()
            holder["p"] = json.loads(json.dumps(payload, ensure_ascii=False))
        results[f"{event}/render_handle_eew_only"] = bench(
            iters, warmup, render2_setup,
            lambda: handle_eew(holder["p"], sink.append, st,
                               eew_send_lora_only=sink.append,
                               eew_send_discord_combined=lambda a, b: None))

        # 2c. render with cold epicenter_en lru_cache
        def render_cold_setup():
            render2_setup(); ns["epicenter_en"].cache_clear()
        results[f"{event}/render_handle_eew_cold_cache"] = bench(
            iters, warmup, render_cold_setup,
            lambda: handle_eew(holder["p"], sink.append, st,
                               eew_send_lora_only=sink.append,
                               eew_send_discord_combined=lambda a, b: None))

        # 3. v4.0 Japanese guard on main+map texts
        results[f"{event}/guard_v40_main_map"] = bench(
            iters, warmup, lambda: None,
            lambda: (guard(main_msg, "eew"), guard(map_msg, "eew")))

        # 4. split (worker-side in Python: after queue get)
        results[f"{event}/split_main_map"] = bench(
            iters, warmup, lambda: None,
            lambda: (split_message(main_msg), split_message(map_msg)))

        # 5. queue enqueue: real send_text(urgent) x2 (dedup + put)
        for ver in ("v39", "v40"):
            h = Harness(ns, ver)
            results[f"{event}/enqueue_send_text_x2_{ver}"] = bench(
                iters, warmup, h.reset_between_iters,
                lambda h=h: (h.send_text(main_msg, urgent=True),
                             h.send_text(map_msg, urgent=True)))

        # 6. worker acquire + split + pre-send (up to sendText call),
        #    first chunk (main msg) only
        for ver in ("v39", "v40"):
            h = Harness(ns, ver)
            def worker_setup(h=h):
                h.reset_between_iters()
                h.send_text(main_msg, urgent=True)
                h.send_text(map_msg, urgent=True)
                h._final_guard_hashes.clear()
            def worker_body(h=h):
                item = h._send_queue.get()
                chunk = split_message(item.text)[0]
                h._send_text_internal(chunk)  # lora_iface=None: stops
                # exactly where sendText() would be called
            results[f"{event}/worker_get_split_presend_first_{ver}"] = bench(
                iters, warmup, worker_setup, worker_body)

        # 7. TOTAL processing core, first chunk:
        #    json.loads -> handle_eew(render+enqueue x2+discord put)
        #    -> queue get -> split -> pre-send (before sendText)
        for ver in ("v39", "v40"):
            h = Harness(ns, ver); stt = fresh_state(ns)
            def total_setup(h=h, stt=stt, eid=eid):
                h.reset_between_iters(); reset_state(stt, eid)
            def total_body(h=h, stt=stt, raw=raw):
                dispatch(h, json.loads(raw), stt)
                item = h._send_queue.get()
                chunk = split_message(item.text)[0]
                h._send_text_internal(chunk)
            results[f"{event}/total_core_first_chunk_{ver}"] = bench(
                iters, warmup, total_setup, total_body)

    # Wolfx path (eewtest event): json.loads + wolfx_to_internal_eew,
    # then the same total core from the converted payload
    wolfx_raw = json.dumps(WOLFX_RAW, ensure_ascii=False)
    results["eewtest/json_parse_wolfx_convert"] = bench(
        iters, warmup, lambda: None,
        lambda: ns["wolfx_to_internal_eew"](json.loads(wolfx_raw)))
    h = Harness(ns, "v39"); stw = fresh_state(ns)
    def wolfx_total_setup():
        h.reset_between_iters(); reset_state(stw, "bench-eewtest")
    def wolfx_total_body():
        payload = ns["wolfx_to_internal_eew"](json.loads(wolfx_raw))
        dispatch(h, payload, stw)
        item = h._send_queue.get()
        h._send_text_internal(split_message(item.text)[0])
    results["eewtest/total_core_first_chunk_wolfx_v39"] = bench(
        iters, warmup, wolfx_total_setup, wolfx_total_body)

    # INFO-logging variant of render (formatting only, NullHandler):
    # bounds the log.info cost handle_eew would pay in production
    # before any file I/O.
    ns["log"].setLevel(logging.INFO)
    payload = p2p_payload("eewtest"); stl = fresh_state(ns); sinkl: list[str] = []
    holderl: dict[str, Any] = {}
    def log_setup():
        reset_state(stl, "bench-eewtest"); sinkl.clear()
        holderl["p"] = json.loads(json.dumps(payload, ensure_ascii=False))
    results["eewtest/render_handle_eew_info_logging"] = bench(
        iters, warmup, log_setup,
        lambda: handle_eew(holderl["p"], sinkl.append, stl,
                           eew_send_lora_only=sinkl.append,
                           eew_send_discord_combined=lambda a, b: None))
    ns["log"].setLevel(logging.WARNING)

    # timer overhead reference
    results["_timer_overhead_empty"] = bench(iters, warmup, lambda: None, lambda: None)

    assert not ns["_unknown_calls"], ns["_unknown_calls"]

    cpu = ""
    try:
        for line in Path("/proc/cpuinfo").read_text().splitlines():
            if line.startswith("model name"):
                cpu = line.split(":", 1)[1].strip(); break
    except OSError:
        pass
    meta = {
        "python": platform.python_version(),
        "platform": platform.platform(),
        "cpu": cpu,
        "iterations": iters, "warmup": warmup,
        "rendered": rendered,
        "extracted_lines": lines,
        "dict_entries": sum(len(v) for v in ns["_dict"].values()),
    }
    print(f"# Python EEW latency bench  iters={iters} warmup={warmup}")
    print(f"# Python {meta['python']}  {meta['platform']}")
    print(f"# CPU {cpu}")
    for ev, texts in rendered.items():
        for t in texts:
            print(f"# rendered[{ev}]: {t}")
    width = max(len(k) for k in results)
    for k in sorted(results):
        r = results[k]
        print(f"{k:<{width}}  median {r['median_us']:>9.2f} us  "
              f"p95 {r['p95_us']:>9.2f} us  max {r['max_us']:>10.2f} us  "
              f"mean {r['mean_us']:>9.2f} us")
    if "--json" in sys.argv:
        out = Path(sys.argv[sys.argv.index("--json") + 1])
        out.write_text(json.dumps({"meta": meta, "results": results},
                                  ensure_ascii=False, indent=2),
                       encoding="utf-8")
        print(f"# json -> {out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

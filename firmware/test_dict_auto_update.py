#!/usr/bin/env python3
import json
import tempfile
import unittest
from pathlib import Path

import dict_auto_update as d


class TestDictAutoUpdate(unittest.TestCase):
    def test_collect_and_apply_gate(self):
        with tempfile.TemporaryDirectory() as td:
            td = Path(td)
            logs = td / "logs"
            logs.mkdir()
            (logs / "a.log").write_text(
                "2026-12-20 06:05:04 [INFO] send: [tx] prio=5 lora=OK "
                "[MW] <Lv.2> Gale: Marine forecast region (code 1024)\n"
                "2026-12-20 06:06:04 [INFO] send: [tx] prio=2 lora=OK "
                "[EEW #1] 存在しない震源名 | M:? [P2P]\n"
                "2026-12-20 06:07:04 [INFO] send: [tx] prio=5 lora=OK "
                "[[MARINE WARNING]] 2026/12/20 05:35 [DCR]\n",
                encoding="utf-8",
            )
            reg = td / "registry.json"
            total, new = d.collect(logs, reg)
            self.assertEqual((total, new), (2, 2))
            entries = json.loads(reg.read_text(encoding="utf-8"))
            kinds = sorted(e["kind"] for e in entries.values())
            self.assertEqual(kinds, ["code", "japanese"])

            dict_path = td / "dict.json"
            dict_path.write_text(json.dumps({"marine_region": {}}))
            cand = td / "cand.json"
            cand.write_text(json.dumps([
                {"section": "marine_region", "key": "1024",
                 "ja": "例示海域", "en": "Example Region",
                 "category": "地名", "source": "spec table",
                 "verified": True, "status": "pending",
                 "occurrence": {"first_seen": "2026-12-20 06:05:03",
                                "last_seen": "2026-12-20 06:05:03",
                                "count": 1, "route": "satellite",
                                "line": "[MW] Gale (code 1024)"}},
                {"section": "epicenter", "key": "存在しない震源名",
                 "en": "Guessed", "source": "machine translation",
                 "verified": False, "status": "pending"},
            ]))
            # No registration without presentation + approval.
            registered, refused = d.apply_candidates(cand, dict_path)
            self.assertEqual(len(registered), 0)
            self.assertEqual(len(refused), 2)
            # Presentation by mail (fake sender) marks presented.
            sent = []
            def fake_sender(subject, body):
                sent.append((subject, body))
                return True, "sent (fake)"
            results = d.present_candidates(cand, td / "mail",
                                           sender=fake_sender)
            self.assertEqual(len(results), 2)
            self.assertTrue(all(r[2] for r in results))
            self.assertIn("例示海域", sent[0][1])
            self.assertIn("Example Region", sent[0][1])
            self.assertIn("spec table", sent[0][1])
            self.assertIn("[MW] Gale (code 1024)", sent[0][1])
            # Presented but not approved: still refused.
            registered, refused = d.apply_candidates(cand, dict_path)
            self.assertEqual(len(registered), 0)
            # Approve one, reject the other.
            ok, _ = d.decide_candidate(cand, "marine_region", "1024",
                                       True)
            self.assertTrue(ok)
            ok, _ = d.decide_candidate(cand, "epicenter",
                                       "存在しない震源名", False)
            self.assertTrue(ok)
            registered, refused = d.apply_candidates(cand, dict_path)
            self.assertEqual(len(registered), 1)
            self.assertEqual(len(refused), 1)
            data = json.loads(dict_path.read_text(encoding="utf-8"))
            self.assertEqual(data["marine_region"]["1024"]["en"],
                             "Example Region")
            self.assertNotIn("epicenter", data)
            statuses = {c["key"]: c["status"] for c in
                        json.loads(cand.read_text(encoding="utf-8"))}
            self.assertEqual(statuses["1024"], "registered")
            self.assertEqual(statuses["存在しない震源名"], "rejected")
            # Mail failure keeps status pending.
            cand2 = td / "cand2.json"
            cand2.write_text(json.dumps([
                {"section": "marine_region", "key": "9999",
                 "en": "Nowhere", "source": "spec", "verified": True,
                 "status": "pending"}]))
            results = d.present_candidates(
                cand2, td / "mail2",
                sender=lambda s, b: (False, "SMTP env not configured"))
            self.assertFalse(results[0][2])
            self.assertEqual(json.loads(
                cand2.read_text(encoding="utf-8"))[0]["status"],
                "pending")


    def test_collect_unknown_with_raw_frame(self):
        with tempfile.TemporaryDirectory() as td:
            td = Path(td)
            logs = td / "logs"
            logs.mkdir()
            (logs / "a.log").write_text(
                "2026-12-20 06:05:03 [WARNING] system: [unknown] "
                "衛星 MT43 Dc14 [MW] <Lv.2> Gale: Marine forecast "
                "region (code 1024)\n"
                "2026-12-20 06:05:03 [WARNING] system: [unknown-raw] "
                "衛星 MT43 Dc14 raw=$QZQSM,57,ABCDEF*12\n"
                "2026-12-20 06:06:03 [WARNING] system: [unknown] "
                "衛星 MT44 provider1 未知の自治体名\n"
                "2026-12-20 06:06:03 [WARNING] system: [unknown-raw] "
                "衛星 MT44 provider1 raw=$QZQSM,56,123456*34\n",
                encoding="utf-8",
            )
            reg = td / "registry.json"
            total, new = d.collect(logs, reg)
            self.assertEqual((total, new), (2, 2))
            entries = list(json.loads(
                reg.read_text(encoding="utf-8")).values())
            by_cat = {e["category"]: e for e in entries}
            self.assertEqual(by_cat["MT43 Dc14"]["codes"], ["1024"])
            self.assertEqual(by_cat["MT43 Dc14"]["raw_frame"],
                             "$QZQSM,57,ABCDEF*12")
            self.assertEqual(by_cat["MT44 provider1"]["route"],
                             "satellite")
            self.assertIn("未知の自治体名",
                          by_cat["MT44 provider1"]["japanese_original"])
            self.assertEqual(by_cat["MT44 provider1"]["raw_frame"],
                             "$QZQSM,56,123456*34")

    def test_smtp_settings_config_fallback(self):
        with tempfile.TemporaryDirectory() as td:
            cfg = Path(td) / "config.json"
            cfg.write_text(json.dumps({
                "ALERT_SMTP_HOST": "cfg-host",
                "ALERT_SMTP_PORT": 587,
                "ALERT_SMTP_USER": "cfg-user",
                "ALERT_SMTP_PASSWORD": "cfg-pass",
                "ALERT_SMTP_FROM": "cfg-from@example.jp",
                "ALERT_MAIL_TO": "jpeqtx@gmail.com",
            }))
            s = d.smtp_settings(env={}, config_path=cfg)
            self.assertEqual(s["host"], "cfg-host")
            self.assertEqual(int(s["port"]), 587)
            self.assertEqual(s["user"], "cfg-user")
            self.assertEqual(s["from"], "cfg-from@example.jp")
            self.assertEqual(s["to"], "jpeqtx@gmail.com")
            # Environment wins over config, field by field.
            s = d.smtp_settings(
                env={"JPEQ_DICT_SMTP_HOST": "env-host"},
                config_path=cfg)
            self.assertEqual(s["host"], "env-host")
            self.assertEqual(s["user"], "cfg-user")
            # Missing config and env: incomplete, no exception,
            # and check fails without sending anything.
            s = d.smtp_settings(env={},
                                config_path=Path(td) / "none.json")
            self.assertEqual(s["host"], "")
            ok, detail = d.check_smtp(s)
            self.assertFalse(ok)
            self.assertNotIn("cfg-pass", detail)


if __name__ == "__main__":
    unittest.main()


class TestCollectIdempotent(unittest.TestCase):
    def test_triple_forms_merge_and_rescan_is_idempotent(self):
        with tempfile.TemporaryDirectory() as td:
            td = Path(td)
            logs = td / "logs"
            logs.mkdir()
            line = "[MW] <Lv.2> Gale: Marine forecast region (code 1024)"
            (logs / "a.log").write_text(
                "2026-12-20 06:05:03 [WARNING] system: [unknown] "
                f"衛星 MT43 Dc14 {line}\n"
                "2026-12-20 06:05:04 [INFO] send: [tx] prio=5 "
                f"kind=1 id=00000001 tg=1 chunk=1/1 wait_s=0 "
                f"send_ms=1 lora=OK mqtt=Q discord=Q {line}\n"
                "2026-12-20 07:05:03 [WARNING] system: [unknown] "
                f"衛星 MT43 Dc14 {line}\n",
                encoding="utf-8")
            reg = td / "registry.json"
            total, new = d.collect(logs, reg)
            self.assertEqual((total, new), (1, 1))
            first = reg.read_text(encoding="utf-8")
            entry = list(json.loads(first).values())[0]
            self.assertEqual(entry["count"], 2)
            self.assertEqual(entry["route"], "satellite")
            self.assertEqual(entry["category"], "MT43 Dc14")
            self.assertEqual(entry["line"], line)
            # Hourly rescan of the same logs changes nothing.
            total, new = d.collect(logs, reg)
            self.assertEqual((total, new), (1, 0))
            self.assertEqual(reg.read_text(encoding="utf-8"), first)

    def test_legacy_registry_normalised(self):
        with tempfile.TemporaryDirectory() as td:
            td = Path(td)
            logs = td / "logs"
            logs.mkdir()
            line = "[MW] Gale (code 1024)"
            (logs / "a.log").write_text(
                "2026-12-20 06:05:03 [WARNING] system: [unknown] "
                f"衛星 MT43 Dc14 {line}\n", encoding="utf-8")
            reg = td / "registry.json"
            reg.write_text(json.dumps({
                "code|" + line: {
                    "kind": "code", "route": "network",
                    "category": None, "line": line, "count": 48,
                    "status": "pending", "first_seen": "",
                    "last_seen": ""},
                "code|mqtt=Q discord=Q " + line: {
                    "kind": "code", "route": "network",
                    "category": "", "line": "mqtt=Q discord=Q " + line,
                    "count": 50, "status": "candidate_presented",
                    "first_seen": "", "last_seen": ""},
                "code|2026-12-20 06:05:03 [WARNING] system: "
                "[unknown] 衛星 MT43 Dc14 " + line: {
                    "kind": "code", "route": "network",
                    "category": "", "count": 96,
                    "line": "2026-12-20 06:05:03 [WARNING] system: "
                            "[unknown] 衛星 MT43 Dc14 " + line,
                    "status": "pending", "first_seen": "",
                    "last_seen": ""},
            }), encoding="utf-8")
            total, new = d.collect(logs, reg)
            self.assertEqual((total, new), (1, 0))
            entry = list(json.loads(
                reg.read_text(encoding="utf-8")).values())[0]
            self.assertEqual(entry["count"], 1)
            self.assertEqual(entry["route"], "satellite")
            self.assertEqual(entry["category"], "MT43 Dc14")
            self.assertEqual(entry["status"], "candidate_presented")

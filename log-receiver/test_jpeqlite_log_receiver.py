#!/usr/bin/env python3
"""Tests for jpeqlite_log_receiver.py (stdlib unittest only).

Run: python3 -m unittest test_jpeqlite_log_receiver -v
(or python3 test_jpeqlite_log_receiver.py)
"""

import http.client
import json
import tempfile
import threading
import unittest
from http.server import ThreadingHTTPServer
from pathlib import Path

import jpeqlite_log_receiver as recv

BODY = (
    "2026-12-17 18:04:53 [INFO] weather: [wx] R8 sweep\n"
    "2026-12-17 18:05:01 [WARNING] marine: [mw] gale\n"
).encode("utf-8")


class StoreLogTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.log_dir = Path(self.tmp.name) / "JPEQLITE" / "logs"

    def tearDown(self):
        self.tmp.cleanup()

    def test_store_verbatim_with_hash_suffix(self):
        status, stored, digest = recv.store_log(
            self.log_dir, "jpeqlite-log-20261217-180453.log", BODY)
        self.assertEqual(status, "stored")
        self.assertEqual(stored.read_bytes(), BODY)
        self.assertTrue(stored.name.startswith(
            "jpeqlite-log-20261217-180453-"))
        self.assertTrue(stored.name.endswith(".log"))
        self.assertIn(digest[:16], stored.name)
        # No temp files left behind.
        self.assertEqual(
            [p.name for p in self.log_dir.iterdir()], [stored.name])

    def test_retry_same_body_is_duplicate_even_with_new_name(self):
        recv.store_log(self.log_dir,
                       "jpeqlite-log-20261217-180453.log", BODY)
        status, stored, _ = recv.store_log(
            self.log_dir, "jpeqlite-log-20261217-181453.log", BODY)
        self.assertEqual(status, "duplicate")
        self.assertEqual(len(list(self.log_dir.glob("*.log"))), 1)
        self.assertEqual(stored.read_bytes(), BODY)

    def test_same_name_different_body_does_not_overwrite(self):
        recv.store_log(self.log_dir, "jpeqlite-log-x.log", BODY)
        status, stored, _ = recv.store_log(
            self.log_dir, "jpeqlite-log-x.log", BODY + b"more\n")
        self.assertEqual(status, "stored")
        self.assertEqual(len(list(self.log_dir.glob("*.log"))), 2)
        self.assertEqual(stored.read_bytes(), BODY + b"more\n")

    def test_valid_filename(self):
        self.assertTrue(recv.valid_filename(
            "jpeqlite-log-20261217-180453.log"))
        self.assertTrue(recv.valid_filename(
            "jpeqlite-log-uptime123s.log"))
        for bad in ("../escape.log", "a/b.log", "a\\b.log",
                    ".hidden.log", "noext", "x.txt", "x..log",
                    "", "sp ace.log", "semi;colon.log"):
            self.assertFalse(recv.valid_filename(bad), bad)


class HttpTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.log_dir = Path(self.tmp.name) / "logs"
        receiver = recv.Receiver(self.log_dir, token="test-token",
                                 max_bytes=4096)
        self.server = ThreadingHTTPServer(
            ("127.0.0.1", 0), recv.make_handler(receiver))
        self.port = self.server.server_address[1]
        self.thread = threading.Thread(
            target=self.server.serve_forever, daemon=True)
        self.thread.start()

    def tearDown(self):
        self.server.shutdown()
        self.server.server_close()
        self.tmp.cleanup()

    def post(self, body=BODY, filename="jpeqlite-log-20261217-180453.log",
             token="test-token", path="/jpeqlite/log"):
        conn = http.client.HTTPConnection("127.0.0.1", self.port,
                                          timeout=5)
        headers = {"Content-Type": "text/plain; charset=utf-8",
                   "X-JPEQLITE-Filename": filename}
        if token is not None:
            headers["X-JPEQLITE-Token"] = token
        conn.request("POST", path, body=body, headers=headers)
        resp = conn.getresponse()
        payload = json.loads(resp.read().decode("utf-8"))
        conn.close()
        return resp.status, payload

    def test_health(self):
        conn = http.client.HTTPConnection("127.0.0.1", self.port,
                                          timeout=5)
        conn.request("GET", "/health")
        resp = conn.getresponse()
        self.assertEqual(resp.status, 200)
        resp.read()
        conn.close()

    def test_post_stores_then_duplicate(self):
        code, payload = self.post()
        self.assertEqual(code, 201)
        self.assertEqual(payload["status"], "stored")
        self.assertEqual(payload["bytes"], len(BODY))
        stored = self.log_dir / payload["file"]
        self.assertEqual(stored.read_bytes(), BODY)
        code, payload = self.post(
            filename="jpeqlite-log-20261217-190000.log")
        self.assertEqual(code, 200)
        self.assertEqual(payload["status"], "duplicate")
        self.assertEqual(len(list(self.log_dir.glob("*.log"))), 1)

    def test_token_required(self):
        code, _ = self.post(token=None)
        self.assertEqual(code, 403)
        code, _ = self.post(token="wrong")
        self.assertEqual(code, 403)
        self.assertFalse(self.log_dir.exists() and
                         list(self.log_dir.glob("*.log")))

    def test_bad_filename_and_path_and_size(self):
        code, _ = self.post(filename="../escape.log")
        self.assertEqual(code, 400)
        code, _ = self.post(path="/other")
        self.assertEqual(code, 404)
        code, _ = self.post(body=b"x" * 4097)
        self.assertEqual(code, 413)
        code, _ = self.post(body=b"")
        self.assertEqual(code, 400)


if __name__ == "__main__":
    unittest.main()

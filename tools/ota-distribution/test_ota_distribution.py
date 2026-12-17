#!/usr/bin/env python3
"""Tests: sign_manifest + serve_ota allowlist."""
import hashlib
import hmac
import json
import os
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import serve_ota  # noqa: E402
import sign_manifest as sm  # noqa: E402

failures = 0


def check(cond, name):
    global failures
    if not cond:
        print("FAIL", name)
        failures += 1


with tempfile.TemporaryDirectory() as td:
    key = bytes.fromhex("aa" * 32)  # test key only
    dict_path = os.path.join(td, "dcr_dict.dict")
    open(dict_path, "wb").write(b"JPD1-test-dictionary")
    manifest = {
        "schema": 1, "version": "1.2.3",
        "files": [sm.entry(dict_path, "dictionary",
                           "http://<old-pc-lan-address>:8766/ota/")],
        "signature": "0" * 64,
    }
    data = json.dumps(manifest, indent=2).encode() + b"\n"
    signed = sm.sign_bytes(data, key)
    check(sm.verify_bytes(signed, key), "verify signed")
    check(not sm.verify_bytes(signed.replace(b"1.2.3", b"9.9.9"),
                              key), "tamper rejected")
    check(not sm.verify_bytes(signed, bytes.fromhex("bb" * 32)),
          "wrong key rejected")
    check(not sm.verify_bytes(b"{}", key), "unsigned rejected")
    # Cross-check MAC against an independent computation.
    zeroed = sm.SIG_RE.sub(b'"signature": "' + b"0" * 64 + b'"',
                           signed)
    expect = hmac.new(key, zeroed, hashlib.sha256).hexdigest()
    check(expect.encode() in signed, "mac matches independent")
    # Serve allowlist: manifest + listed files only.
    open(os.path.join(td, "manifest.json"), "wb").write(signed)
    open(os.path.join(td, "secret.txt"), "w").write("x")
    names = serve_ota.allowed_names(td)
    check(names == {"manifest.json", "dcr_dict.dict"},
          f"allowlist {names}")

print("ota_distribution:", "FAIL" if failures else "ok")
sys.exit(1 if failures else 0)

#!/usr/bin/env python3
"""sign_manifest.py -- JPEQ Lite OTA manifest maker + signer.

Runs on the old JPEQ PC (distribution host).  Builds manifest.json
(schema 1) from firmware/dictionary files, computing SHA-256 and
size per entry, then signs it with HMAC-SHA256: the signature
field's 64 hex chars are zeroed, the MAC is taken over the whole
file bytes, and the hex is written back into the field.  The
device verifies the same way (ota/include/jpeqlite/
manifest_sign.hpp).  The key file holds 64 lower hex chars and
must never enter any repository; the same value goes into the
device's send_config.h as OTA_SIGN_KEY_HEX.

Examples:
  python3 sign_manifest.py --genkey ota_sign_key.hex
  python3 sign_manifest.py --key ota_sign_key.hex \
      --version 1.2.3 --base-url http://<old-pc-lan-address>:8766/ota/ \
      --dictionary dcr_dict.dict --dictionary jpeq_dict.dict \
      --firmware JPEQLITE.ino.bin --out manifest.json
  python3 sign_manifest.py --key ota_sign_key.hex \
      --verify manifest.json
"""
from __future__ import annotations

import argparse
import hashlib
import hmac
import json
import os
import re
import secrets
import sys
from datetime import datetime, timezone

SIG_RE = re.compile(rb'"signature"\s*:\s*"([0-9a-f]{64})"')


def load_key(path: str) -> bytes:
    text = open(path).read().strip()
    if not re.fullmatch(r"[0-9a-f]{64}", text):
        raise SystemExit(f"key file {path}: want 64 lower hex chars")
    return bytes.fromhex(text)


def sign_bytes(data: bytes, key: bytes) -> bytes:
    m = SIG_RE.search(data)
    if not m:
        raise SystemExit("manifest has no signature field to sign")
    zeroed = data[: m.start(1)] + b"0" * 64 + data[m.end(1):]
    mac = hmac.new(key, zeroed, hashlib.sha256).hexdigest()
    return data[: m.start(1)] + mac.encode() + data[m.end(1):]


def verify_bytes(data: bytes, key: bytes) -> bool:
    m = SIG_RE.search(data)
    if not m:
        return False
    zeroed = data[: m.start(1)] + b"0" * 64 + data[m.end(1):]
    mac = hmac.new(key, zeroed, hashlib.sha256).hexdigest()
    return hmac.compare_digest(mac.encode(), m.group(1))


def entry(path: str, kind: str, base_url: str) -> dict:
    data = open(path, "rb").read()
    name = os.path.basename(path)
    return {
        "path": name,
        "url": base_url.rstrip("/") + "/" + name,
        "sha256": hashlib.sha256(data).hexdigest(),
        "size": len(data),
        "kind": kind,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--genkey", metavar="FILE",
                    help="write a new random key file and exit")
    ap.add_argument("--key", metavar="FILE")
    ap.add_argument("--version")
    ap.add_argument("--base-url")
    ap.add_argument("--firmware", action="append", default=[])
    ap.add_argument("--dictionary", action="append", default=[])
    ap.add_argument("--min-firmware")
    ap.add_argument("--notes", default="")
    ap.add_argument("--out", default="manifest.json")
    ap.add_argument("--verify", metavar="FILE")
    args = ap.parse_args()

    if args.genkey:
        if os.path.exists(args.genkey):
            raise SystemExit(f"{args.genkey} exists; refusing")
        with open(args.genkey, "w") as f:
            f.write(secrets.token_hex(32) + "\n")
        os.chmod(args.genkey, 0o600)
        print(f"key written: {args.genkey} (keep out of repositories)")
        return 0
    if not args.key:
        ap.error("--key is required")
    key = load_key(args.key)
    if args.verify:
        ok = verify_bytes(open(args.verify, "rb").read(), key)
        print("signature ok" if ok else "signature MISMATCH")
        return 0 if ok else 1
    if not args.version or not args.base_url:
        ap.error("--version and --base-url are required to build")
    if not args.firmware and not args.dictionary:
        ap.error("give at least one --firmware or --dictionary")
    manifest = {
        "schema": 1,
        "version": args.version,
        "released_at": datetime.now(timezone.utc).isoformat(),
        "notes": args.notes,
        "files": [entry(p, "firmware", args.base_url)
                  for p in args.firmware]
        + [entry(p, "dictionary", args.base_url)
           for p in args.dictionary],
        "signature": "0" * 64,
    }
    if args.min_firmware:
        manifest["min_firmware"] = args.min_firmware
    data = json.dumps(manifest, indent=2).encode() + b"\n"
    data = sign_bytes(data, key)
    with open(args.out, "wb") as f:
        f.write(data)
    print(f"signed manifest: {args.out} "
          f"({len(manifest['files'])} files)")
    return 0


if __name__ == "__main__":
    sys.exit(main())

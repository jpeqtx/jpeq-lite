#!/usr/bin/env python3
"""serve_ota.py -- OTA distribution server for the old JPEQ PC.

Serves only manifest.json and the files it lists, from one
directory (the JPEQLITE/ota folder on that PC), read-only, no
directory listing, no path traversal.  Plain HTTP on the home
LAN; authenticity comes from the manifest HMAC signature and
per-file SHA-256, not from transport.  Standard library only.

  python3 serve_ota.py --dir ~/JPEQLITE/ota --port 8766
Device side: /config.json OTA_MANIFEST_URL =
  http://<old-pc-lan-address>:8766/ota/manifest.json
"""
from __future__ import annotations

import argparse
import json
import os
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


def allowed_names(directory: str) -> set:
    names = {"manifest.json"}
    try:
        manifest = json.load(open(os.path.join(directory,
                                               "manifest.json")))
        for e in manifest.get("files", []):
            name = os.path.basename(e.get("path", ""))
            if name:
                names.add(name)
    except (OSError, ValueError):
        pass
    return names


def make_handler(directory: str):
    class Handler(BaseHTTPRequestHandler):
        def do_GET(self):  # noqa: N802
            name = os.path.basename(self.path.split("?")[0])
            if name not in allowed_names(directory):
                self.send_error(404)
                return
            path = os.path.join(directory, name)
            try:
                data = open(path, "rb").read()
            except OSError:
                self.send_error(404)
                return
            self.send_response(200)
            self.send_header("Content-Type",
                             "application/json"
                             if name.endswith(".json")
                             else "application/octet-stream")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

        def log_message(self, fmt, *args):
            sys.stderr.write("[ota-serve] %s\n" % (fmt % args))

    return Handler


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--dir", required=True)
    ap.add_argument("--host", default="0.0.0.0")
    ap.add_argument("--port", type=int, default=8766)
    args = ap.parse_args()
    if not os.path.isdir(args.dir):
        raise SystemExit(f"no such directory: {args.dir}")
    server = ThreadingHTTPServer((args.host, args.port),
                                 make_handler(args.dir))
    print(f"serving {args.dir} on {args.host}:{args.port} "
          f"(manifest-listed files only)")
    server.serve_forever()
    return 0


if __name__ == "__main__":
    sys.exit(main())

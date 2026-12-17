#!/usr/bin/env python3
"""jpeqlite_log_receiver.py -- receive rotated JPEQ Lite logs.

Runs on the old JPEQ PC.  The Lite unit keeps two log
generations on itself; the generation rotation discards is
POSTed here over plain HTTP on the home LAN and stored
verbatim in the JPEQLITE folder's logs/ directory, separate
from the Python JPEQ folder.  The unit keeps the chunk pending
until this script answers 2xx, and retries with backoff, so
this PC being off loses nothing.  Retries are deduplicated by
content hash: a chunk whose answer was lost is not stored
twice.

Python standard library only; no packages to install.

Placement (see README.md in this folder): put this file in
~/Documents/python/JPEQLITE/ on the PC and run it from there;
logs then land in ~/Documents/python/JPEQLITE/logs/ by
default.  --log-dir / JPEQLITE_LOG_DIR overrides the folder.

Security notes: this listens for plain HTTP.  Keep it on the
home LAN (do not port-forward it).  Set a token
(--token / JPEQLITE_LOG_TOKEN, matching JPEQLITE_LOG_HTTP_TOKEN
in the unit's send_config.h) and/or --allow-ip for the unit's
address if the LAN has untrusted devices on it.  The token is
never printed.
"""

import argparse
import hashlib
import hmac
import json
import os
import re
import sys
import tempfile
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

DEFAULT_PORT = 8765
DEFAULT_PATH = "/jpeqlite/log"
DEFAULT_MAX_BYTES = 1024 * 1024  # unit chunks are <= 128 KiB

# One path component, .log extension, no traversal.  The unit
# enforces the same rule before sending (log_http.hpp).
FILENAME_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._-]{0,123}\.log$")


def valid_filename(name):
    return (
        isinstance(name, str)
        and ".." not in name
        and FILENAME_RE.match(name) is not None
    )


def stored_name(filename, body):
    """On-disk name: device filename plus a content-hash suffix.

    The suffix makes retries recognisable (same body, same
    suffix, whatever timestamp the retry filename carries) and
    keeps two different chunks that share a device filename
    from overwriting each other.
    """
    digest = hashlib.sha256(body).hexdigest()
    stem = filename[: -len(".log")]
    return f"{stem}-{digest[:16]}.log", digest


def find_duplicate(log_dir, digest):
    """Existing stored file with this exact content, or None."""
    for candidate in sorted(log_dir.glob(f"*-{digest[:16]}.log")):
        try:
            existing = hashlib.sha256(candidate.read_bytes()).hexdigest()
        except OSError:
            continue
        if existing == digest:
            return candidate
    return None


def store_log(log_dir, filename, body):
    """Store one chunk; returns (status, path, digest).

    status is "stored" or "duplicate".  Writes are atomic
    (temp file in the same directory, then rename), so a crash
    or a second POST never leaves a torn .log behind.
    """
    log_dir.mkdir(parents=True, exist_ok=True)
    name, digest = stored_name(filename, body)
    duplicate = find_duplicate(log_dir, digest)
    if duplicate is not None:
        return "duplicate", duplicate, digest
    target = log_dir / name
    fd, tmp_name = tempfile.mkstemp(
        dir=str(log_dir), prefix=".incoming-", suffix=".tmp"
    )
    try:
        with os.fdopen(fd, "wb") as tmp:
            tmp.write(body)
            tmp.flush()
            os.fsync(tmp.fileno())
        # Another POST of the same chunk may have landed while
        # this one was writing; re-check before the rename.
        duplicate = find_duplicate(log_dir, digest)
        if duplicate is not None:
            os.unlink(tmp_name)
            return "duplicate", duplicate, digest
        os.replace(tmp_name, target)
    except BaseException:
        try:
            os.unlink(tmp_name)
        except OSError:
            pass
        raise
    return "stored", target, digest


class Receiver:
    """Configuration shared by request handlers (for tests)."""

    def __init__(self, log_dir, path=DEFAULT_PATH, token="",
                 max_bytes=DEFAULT_MAX_BYTES, allow_ips=()):
        self.log_dir = Path(log_dir)
        self.path = path
        self.token = token or ""
        self.max_bytes = int(max_bytes)
        self.allow_ips = tuple(allow_ips)


def make_handler(receiver):
    class Handler(BaseHTTPRequestHandler):
        server_version = "JPEQLITE-log-receiver/1.0"
        protocol_version = "HTTP/1.1"

        # Quieter, single-line log to stderr; never the token,
        # never the body.
        def log_message(self, fmt, *args):
            sys.stderr.write(
                "%s %s\n" % (self.client_address[0], fmt % args)
            )

        def _reply(self, code, payload):
            body = json.dumps(payload).encode("utf-8")
            self.send_response(code)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(body)
            self.close_connection = True

        def _allowed(self):
            if receiver.allow_ips and \
                    self.client_address[0] not in receiver.allow_ips:
                self._reply(403, {"status": "forbidden"})
                return False
            if receiver.token:
                given = self.headers.get("X-JPEQLITE-Token", "")
                if not hmac.compare_digest(given, receiver.token):
                    self._reply(403, {"status": "forbidden"})
                    return False
            return True

        def do_GET(self):
            if self.path == "/health":
                self._reply(200, {"status": "ok"})
            else:
                self._reply(404, {"status": "not found"})

        def do_POST(self):
            if self.path != receiver.path:
                self._reply(404, {"status": "not found"})
                return
            if not self._allowed():
                return
            filename = self.headers.get("X-JPEQLITE-Filename", "")
            if not valid_filename(filename):
                self._reply(400, {"status": "bad filename"})
                return
            length = self.headers.get("Content-Length")
            try:
                length = int(length)
            except (TypeError, ValueError):
                self._reply(411, {"status": "length required"})
                return
            if length <= 0:
                self._reply(400, {"status": "empty body"})
                return
            if length > receiver.max_bytes:
                self._reply(413, {"status": "too large",
                                  "max_bytes": receiver.max_bytes})
                return
            body = self.rfile.read(length)
            if len(body) != length:
                self._reply(400, {"status": "short body"})
                return
            try:
                status, stored, digest = store_log(
                    receiver.log_dir, filename, body
                )
            except OSError as exc:
                sys.stderr.write("store failed: %s\n" % exc)
                self._reply(500, {"status": "store failed"})
                return
            sys.stderr.write(
                "%s %s %d bytes -> %s\n"
                % (self.client_address[0], status, len(body),
                   stored.name)
            )
            self._reply(
                201 if status == "stored" else 200,
                {"status": status, "file": stored.name,
                 "bytes": len(body), "sha256": digest},
            )

    return Handler


def default_log_dir():
    env = os.environ.get("JPEQLITE_LOG_DIR")
    if env:
        return Path(env).expanduser()
    # Beside this script: ~/Documents/python/JPEQLITE/logs/
    # when the script lives in ~/Documents/python/JPEQLITE/.
    return Path(__file__).resolve().parent / "logs"


def main(argv=None):
    parser = argparse.ArgumentParser(
        description="Receive rotated JPEQ Lite logs over HTTP "
                    "and store them in the JPEQLITE folder."
    )
    parser.add_argument("--host", default="0.0.0.0",
                        help="bind address (default: all interfaces; "
                             "home LAN only, do not port-forward)")
    parser.add_argument("--port", type=int, default=DEFAULT_PORT,
                        help="listen port (default: %(default)s; must "
                             "match JPEQLITE_LOG_HTTP_PORT)")
    parser.add_argument("--path", default=DEFAULT_PATH,
                        help="POST path (default: %(default)s; must "
                             "match JPEQLITE_LOG_HTTP_PATH)")
    parser.add_argument("--log-dir", default=None,
                        help="folder to store logs in (default: "
                             "JPEQLITE_LOG_DIR, else logs/ beside "
                             "this script)")
    parser.add_argument("--token", default=None,
                        help="shared token the unit must send "
                             "(default: JPEQLITE_LOG_TOKEN env; "
                             "empty = no token check)")
    parser.add_argument("--allow-ip", action="append", default=[],
                        metavar="IP",
                        help="only accept POSTs from this address "
                             "(repeatable; default: any LAN address)")
    parser.add_argument("--max-bytes", type=int,
                        default=DEFAULT_MAX_BYTES,
                        help="largest accepted chunk "
                             "(default: %(default)s)")
    args = parser.parse_args(argv)

    log_dir = (Path(args.log_dir).expanduser() if args.log_dir
               else default_log_dir())
    token = args.token if args.token is not None else os.environ.get(
        "JPEQLITE_LOG_TOKEN", "")
    receiver = Receiver(log_dir, path=args.path, token=token,
                        max_bytes=args.max_bytes,
                        allow_ips=args.allow_ip)
    log_dir.mkdir(parents=True, exist_ok=True)
    server = ThreadingHTTPServer((args.host, args.port),
                                 make_handler(receiver))
    sys.stderr.write(
        "JPEQLITE log receiver: http://%s:%d%s -> %s "
        "(token %s, allow-ip %s)\n"
        % (args.host, args.port, args.path, log_dir,
           "set" if token else "not set",
           ",".join(args.allow_ip) if args.allow_ip else "any")
    )
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

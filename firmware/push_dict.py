#!/usr/bin/env python3
"""Push one JPD1 dictionary to JPEQ Lite over USB serial.

Replaces a single dictionary (dcr or jpeq) in the inactive
LittleFS generation and flips /dict/active.txt, without touching
/config.json, state, logs, or the node DB (see
JPEQLITE/src/dict/dict_upload.hpp).  Python standard library only;
serial is driven through termios (Linux, e.g. the Surface).

Usage:
  push_dict.py --port /dev/ttyACM1 --kind dcr ../core/data/dcr_dict.bin
  push_dict.py --port /dev/ttyACM1 --stat-only
  push_dict.py --port /dev/ttyACM1 --rollback          (flip back + reboot)
  push_dict.py --port /dev/ttyACM1 --kind dcr FILE --no-reboot

Default flow: stat (before) -> begin/data/end with per-chunk CRC
and stop-and-wait ACKs -> verify DICTOK sha256 -> reboot -> wait
for the boot banner's dictionary lines -> stat (after) -> compare:
the pushed dictionary's sha256 must match the local file and
/config.json must be byte-identical; state/node files must still
be present (their hashes may legitimately change when the unit
flushes state before rebooting, so those are reported, not
required equal).  Exit status is non-zero on any failure; a failed
or interrupted upload leaves the active dictionary untouched
(bytes sit in device RAM until `dict end` commits them).
"""
import argparse
import base64
import binascii
import hashlib
import os
import struct
import sys
import time

CHUNK = 160            # raw bytes/chunk: line <=240 chars, fits the
                       # 256-byte USB CDC RX queue even before the
                       # device enlarges it on dict begin
MAX_CHUNK = 216        # device limit
GEN_CAP = 1450000      # device per-generation pair cap


def validate_jpd1(data: bytes, kind: str) -> None:
    """Refuse to upload anything that is not a JPD1 image for kind."""
    if len(data) < 64:
        raise ValueError("file too small for a JPD1 dictionary")
    if data[:4] != b"JPD1":
        raise ValueError("bad magic: not a JPD1 dictionary")
    version, header_size = struct.unpack_from("<HH", data, 4)
    total_size, stored_crc = struct.unpack_from("<II", data, 24)
    if version != 1 or header_size != 64:
        raise ValueError(f"unsupported JPD1 version/header {version}/{header_size}")
    if total_size != len(data):
        raise ValueError(f"JPD1 total_size {total_size} != file size {len(data)}")
    crc = binascii.crc32(data[:28] + b"\0\0\0\0" + data[32:]) & 0xFFFFFFFF
    if crc != stored_crc:
        raise ValueError("JPD1 internal CRC mismatch")
    namespace = data[48:64].split(b"\0")[0].decode("ascii", "replace")
    if namespace != kind:
        raise ValueError(f"namespace is {namespace!r}, expected {kind!r} "
                         "(wrong dictionary file for --kind)")
    if len(data) > GEN_CAP - 64:
        raise ValueError("dictionary exceeds the device generation cap")


class SerialPort:
    """Minimal termios serial line transport (115200 8N1, raw)."""

    def __init__(self, path: str, baud: int = 115200):
        import termios
        self._termios = termios
        self.fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        attrs = termios.tcgetattr(self.fd)
        speed = getattr(termios, f"B{baud}")
        attrs[0] = 0                                   # iflag
        attrs[1] = 0                                   # oflag
        attrs[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
        attrs[3] = 0                                   # lflag
        attrs[4] = speed
        attrs[5] = speed
        attrs[6][termios.VMIN] = 0
        attrs[6][termios.VTIME] = 1
        termios.tcsetattr(self.fd, termios.TCSANOW, attrs)
        termios.tcflush(self.fd, termios.TCIOFLUSH)
        self._buf = b""

    def write_line(self, line: str) -> None:
        data = (line + "\n").encode()
        while data:
            n = os.write(self.fd, data)
            data = data[n:]

    def read_line(self, timeout: float):
        """One line without terminator, or None on timeout."""
        deadline = time.monotonic() + timeout
        while True:
            if b"\n" in self._buf:
                line, self._buf = self._buf.split(b"\n", 1)
                return line.rstrip(b"\r").decode("utf-8", "replace")
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                return None
            import select
            ready, _, _ = select.select([self.fd], [], [], remaining)
            if not ready:
                return None
            chunk = os.read(self.fd, 4096)
            if chunk:
                self._buf += chunk

    def close(self):
        os.close(self.fd)


class Device:
    """Protocol driver over a line transport (write_line/read_line)."""

    def __init__(self, transport, log=lambda s: print(s, flush=True)):
        self.t = transport
        self.log = log
        self.seen = []          # non-DICT lines (boot banner etc.)

    def wait_for(self, prefixes, timeout):
        """Wait for a line starting with one of prefixes.

        Unrelated device output (logs, banners) is recorded in
        self.seen and echoed, never mistaken for a reply.
        """
        deadline = time.monotonic() + timeout
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError(f"no reply starting {prefixes} "
                                   f"within {timeout}s")
            line = self.t.read_line(remaining)
            if line is None:
                raise TimeoutError(f"no reply starting {prefixes} "
                                   f"within {timeout}s")
            if any(line.startswith(p) for p in prefixes):
                return line
            if line:
                self.seen.append(line)
                self.log(f"  [dev] {line}")

    def command(self, line, prefixes, timeout=30):
        self.t.write_line(line)
        return self.wait_for(prefixes, timeout)

    def stat(self, timeout=60):
        """dict stat -> (DICTSTAT fields, {path: fields})."""
        self.t.write_line("dict stat")
        fields = {}
        files = {}
        deadline = time.monotonic() + timeout
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError("dict stat did not finish")
            line = self.t.read_line(remaining)
            if line is None:
                raise TimeoutError("dict stat did not finish")
            if line.startswith("DICTSTAT "):
                fields = parse_fields(line)
            elif line.startswith("DICTFILE "):
                f = parse_fields(line)
                files[f.get("path", "?")] = f
            elif line.startswith("DICTSTATEND"):
                return fields, files
            elif line.startswith("DICTERR"):
                raise RuntimeError(line)
            elif line:
                self.seen.append(line)
                self.log(f"  [dev] {line}")

    def push(self, kind: str, data: bytes, chunk: int = CHUNK,
             retries: int = 5):
        sha = hashlib.sha256(data).hexdigest()
        reply = self.command(f"dict begin {kind} {len(data)} {sha}",
                             ("DICTREADY", "DICTERR"))
        if reply.startswith("DICTERR"):
            raise RuntimeError(reply)
        seq = 0
        total_chunks = (len(data) + chunk - 1) // chunk
        for off in range(0, len(data), chunk):
            piece = data[off:off + chunk]
            crc = binascii.crc32(piece) & 0xFFFFFFFF
            line = (f"dict data {seq} {crc:08x} "
                    f"{base64.b64encode(piece).decode()}")
            for attempt in range(retries + 1):
                try:
                    reply = self.command(line, ("DICTACK", "DICTERR"),
                                         timeout=15)
                except TimeoutError:
                    if attempt == retries:
                        raise
                    continue  # lost ACK: device re-ACKs the duplicate
                if reply == f"DICTACK {seq + 1}":
                    break
                if attempt == retries:
                    raise RuntimeError(f"chunk {seq}: {reply}")
                # DICTERR (crc/seq): resend the same chunk.
            seq += 1
            if seq % 200 == 0 or seq == total_chunks:
                self.log(f"  chunk {seq}/{total_chunks}")
        reply = self.command("dict end", ("DICTQUEUED", "DICTERR"))
        if reply.startswith("DICTERR"):
            raise RuntimeError(reply)
        # Commit runs in housekeep (waits out EEW handling).
        reply = self.wait_for(("DICTOK", "DICTERR"), timeout=300)
        if reply.startswith("DICTERR"):
            raise RuntimeError(reply)
        fields = parse_fields(reply)
        if fields.get("sha256") != sha or fields.get("kind") != kind:
            raise RuntimeError(f"commit reply does not match upload: {reply}")
        return fields

    def reboot(self, force=False, timeout=120):
        self.t.write_line("dict reboot force" if force else "dict reboot")
        reply = self.wait_for(("DICTREBOOT", "DICTERR"), timeout=60)
        if reply.startswith("DICTERR"):
            raise RuntimeError(reply)
        # Boot banner dictionary lines prove the flipped generation
        # loaded; collect until both dictionary lines or timeout.
        self.seen = []
        deadline = time.monotonic() + timeout
        dict_lines = []
        while time.monotonic() < deadline:
            line = self.t.read_line(max(0.1, deadline - time.monotonic()))
            if line is None:
                break
            if line:
                self.seen.append(line)
                self.log(f"  [boot] {line}")
            if line.startswith("dictionary gen ") or \
                    line.startswith("jpeq dictionary gen "):
                dict_lines.append(line)
            if line.startswith("commands:"):
                break
        return dict_lines


def parse_fields(line: str) -> dict:
    fields = {}
    for token in line.split()[1:]:
        if "=" in token:
            key, value = token.split("=", 1)
            fields[key] = value
    return fields


def compare(before, after, kind, local_sha):
    """Return a list of problems (empty = survival proven)."""
    problems = []
    b_stat, b_files = before
    a_stat, a_files = after
    if a_stat.get(f"{kind}_sha256") != local_sha:
        problems.append(
            f"active {kind} sha256 {a_stat.get(kind + '_sha256')} "
            f"!= local file {local_sha}")
    if a_stat.get("active") == b_stat.get("active"):
        problems.append("active generation did not change")
    cfg_b = b_files.get("/config.json", {})
    cfg_a = a_files.get("/config.json", {})
    if cfg_b.get("sha256") != cfg_a.get("sha256") or \
            cfg_b.get("absent") != cfg_a.get("absent"):
        problems.append("/config.json changed during dictionary update")
    for path in ("/state/state_store.txt", "/state/dm_history.txt",
                 "/state/nodes.txt", "/ota_state.json"):
        was = b_files.get(path, {})
        now = a_files.get(path, {})
        if "absent" not in was and "absent" in now:
            problems.append(f"{path} disappeared during dictionary update")
    return problems


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--port", required=True, help="e.g. /dev/ttyACM1")
    ap.add_argument("--kind", choices=("dcr", "jpeq"))
    ap.add_argument("--chunk", type=int, default=CHUNK)
    ap.add_argument("--no-reboot", action="store_true",
                    help="flip the generation but do not reboot yet")
    ap.add_argument("--force-reboot", action="store_true",
                    help="reboot even if the send queue is non-empty")
    ap.add_argument("--stat-only", action="store_true")
    ap.add_argument("--rollback", action="store_true",
                    help="flip back to the previous generation + reboot")
    ap.add_argument("--abort", action="store_true",
                    help="abandon any upload in progress on the device")
    ap.add_argument("file", nargs="?")
    args = ap.parse_args(argv)
    if not (1 <= args.chunk <= MAX_CHUNK):
        ap.error(f"--chunk must be 1..{MAX_CHUNK}")

    transport = SerialPort(args.port)
    dev = Device(transport)
    try:
        if args.abort:
            print(dev.command("dict abort", ("DICTABORTED", "DICTERR")))
            return 0
        if args.stat_only:
            stat, files = dev.stat()
            print("DICTSTAT", stat)
            for path, f in sorted(files.items()):
                print("DICTFILE", path, f)
            return 0
        if args.rollback:
            reply = dev.command("dict rollback", ("DICTQUEUED", "DICTERR"))
            if reply.startswith("DICTERR"):
                raise RuntimeError(reply)
            print(dev.wait_for(("DICTOK", "DICTERR"), timeout=300))
            if not args.no_reboot:
                for line in dev.reboot(force=args.force_reboot):
                    print(line)
            stat, _ = dev.stat()
            print("active generation now", stat.get("active"))
            return 0
        if not args.kind or not args.file:
            ap.error("--kind and FILE are required (or --stat-only/"
                     "--rollback/--abort)")
        data = open(args.file, "rb").read()
        validate_jpd1(data, args.kind)
        local_sha = hashlib.sha256(data).hexdigest()
        print(f"{args.file}: {len(data)} bytes sha256={local_sha}")

        try:
            before = dev.stat()
        except TimeoutError:
            before = dev.stat()  # port open may have reset the unit
        print(f"before: active={before[0].get('active')} "
              f"dcr_sha256={before[0].get('dcr_sha256')} "
              f"jpeq_sha256={before[0].get('jpeq_sha256')}")
        if before[0].get(f"{args.kind}_sha256") == local_sha:
            print("active dictionary already matches the local file; "
                  "nothing to do")
            return 0
        fields = dev.push(args.kind, data, chunk=args.chunk)
        print(f"committed: gen={fields.get('gen')} "
              f"prev_gen={fields.get('prev_gen')} "
              f"other={fields.get('other')}")
        if args.no_reboot:
            after = dev.stat()
            problems = compare(before, after, args.kind, local_sha)
            print("flipped but not rebooted: running dictionary is "
                  "still the old one until `dict reboot`")
        else:
            dict_lines = dev.reboot(force=args.force_reboot)
            if not any(l.startswith("dictionary gen ") for l in dict_lines):
                raise RuntimeError("boot banner did not report a loaded "
                                   "dcr dictionary")
            after = dev.stat()
            problems = compare(before, after, args.kind, local_sha)
            print(f"after: active={after[0].get('active')} "
                  f"{args.kind}_sha256={after[0].get(args.kind + '_sha256')}")
        if problems:
            for p in problems:
                print("PROBLEM:", p)
            return 1
        print("dictionary updated; /config.json byte-identical, "
              "state/node files present")
        return 0
    except (RuntimeError, TimeoutError, ValueError) as e:
        print(f"FAILED: {e}", file=sys.stderr)
        print("active dictionary was not flipped unless DICTOK was "
              "printed above; `dict abort` clears any partial upload",
              file=sys.stderr)
        return 1
    finally:
        transport.close()


if __name__ == "__main__":
    sys.exit(main())

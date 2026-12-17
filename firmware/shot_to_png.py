#!/usr/bin/env python3
"""Convert a JPEQLITE `shot` serial dump to PNG (stdlib only).

Usage: shot_to_png.py <serial-capture.txt> <out.png>
Finds the last SHOT-BEGIN..SHOT-END block in the capture, verifies
CRC32, RLE-decodes RGB565, writes an RGB PNG.
"""
import base64
import re
import struct
import sys
import zlib


def main() -> int:
    cap = open(sys.argv[1], "rb").read().decode("utf-8", "replace")
    blocks = re.findall(
        r"SHOT-BEGIN w=(\d+) h=(\d+) fmt=rgb565-rle bytes=(\d+) "
        r"crc32=([0-9a-fA-F]+)\s*\n(.*?)SHOT-END",
        cap, re.S)
    if not blocks:
        print("no SHOT block found", file=sys.stderr)
        return 1
    w, h, nbytes, crc_hex, body = blocks[-1]
    w, h, nbytes = int(w), int(h), int(nbytes)
    rle = base64.b64decode(re.sub(r"[^A-Za-z0-9+/=]", "", body))
    if len(rle) != nbytes:
        print(f"byte count mismatch: {len(rle)} != {nbytes}", file=sys.stderr)
        return 1
    crc = zlib.crc32(rle) & 0xFFFFFFFF
    if crc != int(crc_hex, 16):
        print(f"crc mismatch: {crc:08x} != {crc_hex}", file=sys.stderr)
        return 1
    px = []
    for i in range(0, len(rle), 4):
        count, val = struct.unpack_from("<HH", rle, i)
        px.extend([val] * count)
    if len(px) != w * h:
        print(f"pixel count mismatch: {len(px)} != {w*h}", file=sys.stderr)
        return 1
    raw = bytearray()
    for y in range(h):
        raw.append(0)  # filter: none
        for v in px[y * w:(y + 1) * w]:
            r = (v >> 11) & 0x1F
            g = (v >> 5) & 0x3F
            b = v & 0x1F
            raw += bytes(((r << 3) | (r >> 2), (g << 2) | (g >> 4),
                          (b << 3) | (b >> 2)))

    def chunk(tag, data):
        c = struct.pack(">I", len(data)) + tag + data
        return c + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    png = (b"\x89PNG\r\n\x1a\n"
           + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
           + chunk(b"IDAT", zlib.compress(bytes(raw), 9))
           + chunk(b"IEND", b""))
    open(sys.argv[2], "wb").write(png)
    print(f"{sys.argv[2]}: {w}x{h}, rle {nbytes} bytes, crc ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())

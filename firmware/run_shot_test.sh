#!/bin/sh
# Host round-trip: C++ encode -> serial dump -> shot_to_png.py ->
# pixel verification.  Output to /tmp.
set -eu
cd "$(dirname "$0")"
g++ -std=c++17 -Wall -Wextra -Werror -O1 \
  -fsanitize=address,undefined \
  -IJPEQLITE/src \
  shot_test.cpp -o /tmp/jpeq_lite_shot_test
/tmp/jpeq_lite_shot_test > /tmp/shot-dump.txt
python3 shot_to_png.py /tmp/shot-dump.txt /tmp/shot-test.png
python3 - <<'PYEOF'
import struct, zlib
d = open('/tmp/shot-test.png', 'rb').read()
assert d[:8] == b'\x89PNG\r\n\x1a\n'
pos, idat = 8, b''
while pos < len(d):
    n = struct.unpack('>I', d[pos:pos+4])[0]
    tag = d[pos+4:pos+8]
    if tag == b'IDAT':
        idat += d[pos+8:pos+8+n]
    pos += 12 + n
raw = zlib.decompress(idat)
W, H = 320, 240
stride = 1 + W * 3
def px(x, y):
    o = y * stride + 1 + x * 3
    return tuple(raw[o:o+3])
assert px(0, 0) == (0, 0, 255), px(0, 0)        # title bar blue
assert px(100, 105) == (255, 255, 0), px(100, 105)  # yellow box
assert px(319, 239) == (255, 0, 0), px(319, 239)    # last pixel red
assert px(200, 200) == (0, 0, 0), px(200, 200)      # background
print('shot_test: round-trip ok (encode -> dump -> PNG -> pixels)')
PYEOF

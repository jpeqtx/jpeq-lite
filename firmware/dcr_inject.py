#!/usr/bin/env python3
"""Inject synthetic $DCR1 frames via UDP multicast (239.0.0.43:49343).

Frames are Training/Test class (MT43 Rc=7, MT44 A1=0) so every
rendered chunk carries [[TEST]]. Used to verify Lite's satellite
input path end-to-end without touching the production receiver.

Usage: dcr_inject.py [aso|ash|jalert|all] [repeat]
"""
import socket
import sys
import time


class Builder:
    def __init__(self):
        self.b = bytearray(32)

    def put(self, start, width, v):
        for i in range(width):
            bit = start + i
            if (v >> (width - 1 - i)) & 1:
                self.b[bit // 8] |= 0x80 >> (bit % 8)
            else:
                self.b[bit // 8] &= ~(0x80 >> (bit % 8)) & 0xFF
        return self

    def hex63(self):
        s = "".join(f"{x:02X}" for x in self.b[:31])
        return s + f"{(self.b[31] >> 4) & 0xC:X}"


def crc16(data: bytes) -> int:
    crc = 0xFFFF
    for byte in data:
        crc ^= byte << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 \
                else (crc << 1) & 0xFFFF
    return crc


def dcr1(bd, mt, seq, epoch, svid=56, flags=1):
    body = f"DCR1,1,{seq},{epoch},{svid},{mt},{flags:X},{bd.hex63()}"
    return f"${body}*{crc16(body.encode()):04X}"


def mt43(rc, dc, mo, d, h, mi, it=0):
    bd = Builder()
    bd.put(0, 8, 0x9A).put(8, 6, 43).put(14, 3, rc).put(17, 4, dc)
    bd.put(21, 4, mo).put(25, 5, d).put(30, 5, h).put(35, 6, mi)
    bd.put(41, 2, it).put(214, 6, 1)
    return bd


def aso_volcano(epoch):
    # Dc8 Mt. Aso eruption, Training/Test (Rc=7), 2026-12-14 00:40 JST
    # = 12-13 15:40 UTC. Municipalities as 2026-12-08 real report.
    bd = mt43(7, 8, 12, 13, 15, 40)
    bd.put(50, 3, 0).put(53, 5, 13).put(58, 5, 15).put(63, 6, 40)
    bd.put(69, 7, 52).put(76, 12, 503)
    bd.put(88, 23, 4321400).put(111, 23, 4342800).put(134, 23, 4343300)
    return dcr1(bd, 43, 9001, epoch)


def aso_ash(epoch):
    bd = mt43(7, 9, 12, 13, 15, 40)
    bd.put(53, 5, 13).put(58, 5, 15).put(63, 6, 40)
    bd.put(69, 2, 1).put(71, 12, 503)
    bd.put(83, 3, 1).put(86, 3, 1).put(89, 23, 4321400)
    return dcr1(bd, 43, 9002, epoch)


def jalert_test(epoch):
    # MT44 test form A1=0, A2=111 (J-ALERT), A3=2 provider, following
    # the bit layout in spresense-link/tests/test_dcr_link.cpp.
    bd = Builder()
    bd.put(0, 8, 0x9A).put(8, 6, 44).put(14, 1, 0).put(15, 9, 0)
    pos = 24

    def put(width, v):
        nonlocal pos
        bd.put(pos, width, v)
        pos += width

    put(2, 0)      # A1 = 0 test
    put(9, 111)    # A2 Japan
    put(5, 2)      # A3 FDMA (J-ALERT)
    put(7, 40)     # A4 hazard
    put(2, 3)      # A5 severity
    put(1, 0); put(14, 0); put(2, 0)         # A6 A7 A8
    put(1, 0); put(3, 1); put(10, 1)         # A9 A10 A11=1 instruction
    put(16, 0); put(17, 0); put(5, 0); put(5, 0); put(6, 0)
    put(2, 0); put(15, 0)                    # A17 A18 (pos=146)
    bd.put(146, 1, 0)                        # EX8 prefecture list
    bd.put(147, 64, 43 << 56)                # EX9 first entry = 43
    bd.put(214, 6, 1)                        # Vn
    return dcr1(bd, 44, 9003, epoch, svid=57)


FRAMES = {"aso": aso_volcano, "ash": aso_ash, "jalert": jalert_test}


def main():
    which = sys.argv[1] if len(sys.argv) > 1 else "all"
    repeat = int(sys.argv[2]) if len(sys.argv) > 2 else 1
    names = list(FRAMES) if which == "all" else [which]
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_TTL, 2)
    for r in range(repeat):
        for name in names:
            line = FRAMES[name](int(time.time()))
            sock.sendto(line.encode(), ("239.0.0.43", 49343))
            print(f"sent {name}: {line}")
            time.sleep(0.3)


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Continuous timestamped serial logger for JPEQ Lite spare unit.

Usage: serial_logger.py [device] [logdir]
Defaults: /dev/serial/by-id/usb-Espressif_USB_JTAG_serial_debug_unit_B8:1F:3F:D7:C8:74-if00
          ~/jpeqlite-logs
Each received line is prefixed with local time [YYYY-MM-DD HH:MM:SS.mmm].
Reconnects automatically if the device disappears (reflash / replug).
"""
import os
import sys
import termios
import time
from datetime import datetime

DEVICE = sys.argv[1] if len(sys.argv) > 1 else (
    "/dev/serial/by-id/"
    "usb-Espressif_USB_JTAG_serial_debug_unit_B8:1F:3F:D7:C8:74-if00")
LOGDIR = sys.argv[2] if len(sys.argv) > 2 else os.path.expanduser("~/jpeqlite-logs")


def stamp():
    return datetime.now().strftime("%Y-%m-%d %H:%M:%S.%f")[:-3]


def open_device(path):
    fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    attrs = termios.tcgetattr(fd)
    # raw 115200 8N1, no flow control, ignore modem lines
    attrs[0] = 0
    attrs[1] = 0
    attrs[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
    attrs[3] = 0
    attrs[4] = termios.B115200
    attrs[5] = termios.B115200
    attrs[6][termios.VMIN] = 0
    attrs[6][termios.VTIME] = 1
    termios.tcsetattr(fd, termios.TCSANOW, attrs)
    return fd


def main():
    os.makedirs(LOGDIR, exist_ok=True)
    name = "jpeqlite-serial-%s.log" % datetime.now().strftime("%Y%m%d-%H%M%S")
    logpath = os.path.join(LOGDIR, name)
    with open(os.path.join(LOGDIR, "serial-logger.pid"), "w") as f:
        f.write("%d\n%s\n" % (os.getpid(), logpath))
    log = open(logpath, "a", buffering=1, encoding="utf-8", errors="replace")
    log.write("[%s] [logger] start device=%s log=%s pid=%d\n"
              % (stamp(), DEVICE, logpath, os.getpid()))
    buf = b""
    while True:
        try:
            fd = open_device(DEVICE)
        except OSError as e:
            log.write("[%s] [logger] open failed: %s; retry in 5s\n" % (stamp(), e))
            time.sleep(5)
            continue
        log.write("[%s] [logger] connected\n" % stamp())
        idle_checks = 0
        try:
            while True:
                try:
                    chunk = os.read(fd, 4096)
                except BlockingIOError:
                    chunk = b""
                if not chunk:
                    # A disappeared/re-enumerated USB device reads as
                    # endless empty chunks on the stale fd (seen
                    # 2026-12-17: logger froze twice while the XIAO
                    # rebooted).  Every ~5 s of silence, verify the
                    # by-id path still names the same device; if it
                    # vanished or now points elsewhere, reconnect.
                    idle_checks += 1
                    if idle_checks >= 100:
                        idle_checks = 0
                        try:
                            same = (os.stat(DEVICE).st_rdev ==
                                    os.fstat(fd).st_rdev)
                        except OSError:
                            same = False
                        if not same:
                            log.write("[%s] [logger] device changed; "
                                      "reconnecting\n" % stamp())
                            break
                    time.sleep(0.05)
                    continue
                idle_checks = 0
                buf += chunk
                while b"\n" in buf:
                    line, buf = buf.split(b"\n", 1)
                    text = line.rstrip(b"\r").decode("utf-8", "replace")
                    log.write("[%s] %s\n" % (stamp(), text))
        except OSError as e:
            log.write("[%s] [logger] read error: %s; reconnecting\n" % (stamp(), e))
        finally:
            try:
                os.close(fd)
            except OSError:
                pass
        time.sleep(2)


if __name__ == "__main__":
    main()

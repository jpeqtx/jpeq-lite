#!/usr/bin/env python3
"""Tests: reticulum gateway intake filter + dry-run queue."""
import json
import os
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import reticulum_gateway as rg  # noqa: E402
import yn_r_mqtt as ym  # noqa: E402

failures = 0


def check(cond, name):
    global failures
    if not cond:
        print("FAIL", name)
        failures += 1


LITE = 0x11223344
with tempfile.TemporaryDirectory() as td:
    queue = os.path.join(td, "q.jsonl")
    gw = rg.Gateway({"lite_node": "!11223344", "subscribers": [],
                     "queue_path": queue}, dry_run=True)

    def pkt(from_node=LITE, to=ym.BROADCAST, pid=1,
            port=ym.PORT_TEXT, text=b"[[TEST]] hello"):
        p = ym.RxPacket(from_node=from_node, to_node=to,
                        packet_id=pid)
        p.data = ym.DataMsg(portnum=port, payload=text)
        return p

    check(gw.accept_packet(pkt()) == "[[TEST]] hello", "accept")
    check(gw.accept_packet(pkt()) is None, "duplicate dropped")
    check(gw.accept_packet(pkt(pid=2, from_node=0x99)) is None,
          "other node dropped")
    check(gw.accept_packet(pkt(pid=3, to=0x55)) is None,
          "DM dropped")
    check(gw.accept_packet(pkt(pid=4, port=ym.PORT_NODEINFO))
          is None, "nodeinfo dropped")
    check(gw.deliver("[[TEST]] hello") == 0, "dry-run queues")
    records = [json.loads(x) for x in open(queue)]
    check(records[0]["text"] == "[[TEST]] hello", "queue text")

print("reticulum_gateway:", "FAIL" if failures else "ok")
sys.exit(1 if failures else 0)

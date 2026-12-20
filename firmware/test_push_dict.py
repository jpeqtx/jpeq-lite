#!/usr/bin/env python3
"""Host tests for push_dict.py (fake device transport).

Run: python3 -m unittest test_push_dict -v   (from firmware/)
Uses the real core/data dictionaries for JPD1 validation.
"""
import base64
import binascii
import hashlib
import pathlib
import unittest

import push_dict

DATA = pathlib.Path(__file__).resolve().parent.parent / "core" / "data"
DCR = (DATA / "dcr_dict.bin").read_bytes()
JPEQ = (DATA / "jpeq_dict.bin").read_bytes()


class FakeDevice:
    """Line transport simulating the dict serial protocol.

    drop_ack_once: swallow the first ACK for that seq (lost ACK).
    corrupt_crc_once: answer the first data line with a CRC error.
    """

    def __init__(self, drop_ack_once=None, corrupt_crc_once=False):
        self.out = []
        self.buf = bytearray()
        self.declared = None
        self.seq = 0
        self.active = "a"
        self.drop_ack_once = drop_ack_once
        self.corrupt_crc_once = corrupt_crc_once
        self.rebooted = False

    def write_line(self, line):
        tok = line.split(" ")
        if tok[:2] == ["dict", "stat"]:
            gen = self.active
            sha = hashlib.sha256(DCR).hexdigest() if gen == "b" else "0" * 64
            self.out.append(
                f"DICTSTAT active={gen} dcr_size={len(DCR)} "
                f"dcr_sha256={sha} jpeq_size={len(JPEQ)} "
                f"jpeq_sha256={hashlib.sha256(JPEQ).hexdigest()} "
                "fs_used=1 fs_total=2 upload=idle received=0/0")
            self.out.append("DICTFILE path=/config.json size=10 "
                            "sha256=" + "c" * 64)
            self.out.append("DICTFILE path=/state/nodes.txt size=5 "
                            "sha256=" + "d" * 64)
            self.out.append("DICTSTATEND")
        elif tok[:2] == ["dict", "begin"]:
            self.declared = (tok[2], int(tok[3]), tok[4])
            self.seq = 0
            self.buf = bytearray()
            self.out.append(f"DICTREADY kind={tok[2]} size={tok[3]} "
                            "chunk_max=216")
        elif tok[:2] == ["dict", "data"]:
            seq, crc, b64 = int(tok[2]), tok[3], tok[4]
            piece = base64.b64decode(b64)
            if self.corrupt_crc_once:
                self.corrupt_crc_once = False
                self.out.append(f"DICTERR data_crc expect={self.seq}")
                return
            assert f"{binascii.crc32(piece) & 0xFFFFFFFF:08x}" == crc
            if seq == self.seq:
                self.buf += piece
                self.seq += 1
            elif seq == self.seq - 1:
                pass  # duplicate: re-ACK only
            else:
                self.out.append(f"DICTERR data_seq expect={self.seq}")
                return
            if self.drop_ack_once == seq:
                self.drop_ack_once = None
                return  # ACK lost on the wire
            self.out.append(f"DICTACK {self.seq}")
        elif tok[:2] == ["dict", "end"]:
            kind, size, sha = self.declared
            assert len(self.buf) == size
            assert hashlib.sha256(bytes(self.buf)).hexdigest() == sha
            self.active = "b" if self.active == "a" else "a"
            self.out.append("DICTQUEUED what=commit")
            self.out.append(
                f"DICTOK kind={kind} gen={self.active} prev_gen=a "
                f"size={size} sha256={sha} other=jpeq:copied "
                "reboot_required=1")
        elif tok[:2] == ["dict", "reboot"]:
            self.rebooted = True
            self.out.append("DICTQUEUED what=reboot")
            self.out.append("DICTREBOOT")
            self.out.append("JPEQLITE 0.2.1 boot")
            self.out.append(f"dictionary gen {self.active}: 5104 entries, "
                            f"{len(DCR)} bytes")
            self.out.append(f"jpeq dictionary gen {self.active}: 5485 "
                            f"entries, {len(JPEQ)} bytes")
            self.out.append("commands: lat / txstat / ...")
        elif tok[:2] == ["dict", "abort"]:
            self.out.append("DICTABORTED")
        else:
            self.out.append("some unrelated device log line")

    def read_line(self, timeout):
        if self.out:
            return self.out.pop(0)
        return None  # immediate timeout for the fake


class ValidateTest(unittest.TestCase):
    def test_real_dictionaries(self):
        push_dict.validate_jpd1(DCR, "dcr")
        push_dict.validate_jpd1(JPEQ, "jpeq")

    def test_wrong_kind_refused(self):
        with self.assertRaises(ValueError):
            push_dict.validate_jpd1(JPEQ, "dcr")

    def test_corruption_refused(self):
        bad = bytearray(DCR)
        bad[5000] ^= 0xFF
        with self.assertRaises(ValueError):
            push_dict.validate_jpd1(bytes(bad), "dcr")
        with self.assertRaises(ValueError):
            push_dict.validate_jpd1(b"not a dictionary at all" * 10, "dcr")
        with self.assertRaises(ValueError):
            push_dict.validate_jpd1(DCR[:-10], "dcr")


class PushTest(unittest.TestCase):
    def make_dev(self, **kw):
        return push_dict.Device(FakeDevice(**kw), log=lambda s: None)

    def test_full_push_and_reboot(self):
        dev = self.make_dev()
        before = dev.stat()
        fields = dev.push("dcr", DCR)
        self.assertEqual(fields["gen"], "b")
        lines = dev.reboot()
        self.assertTrue(any(l.startswith("dictionary gen b")
                            for l in lines))
        after = dev.stat()
        problems = push_dict.compare(
            before, after, "dcr", hashlib.sha256(DCR).hexdigest())
        self.assertEqual(problems, [])

    def test_lost_ack_duplicate_chunk(self):
        # ACK for chunk 3 is lost; the tool resends it and the
        # device re-ACKs without appending twice (fake asserts the
        # final size/sha, so a double append would fail here).
        dev = self.make_dev(drop_ack_once=3)
        fields = dev.push("dcr", DCR)
        self.assertEqual(fields["sha256"],
                         hashlib.sha256(DCR).hexdigest())

    def test_crc_error_retry(self):
        dev = self.make_dev(corrupt_crc_once=True)
        fields = dev.push("jpeq", JPEQ)
        self.assertEqual(fields["kind"], "jpeq")

    def test_compare_detects_config_change(self):
        before = ({"active": "a"},
                  {"/config.json": {"sha256": "a" * 64}})
        after = ({"active": "b", "dcr_sha256": "x"},
                 {"/config.json": {"sha256": "b" * 64}})
        problems = push_dict.compare(before, after, "dcr", "x")
        self.assertTrue(any("config" in p for p in problems))

    def test_compare_detects_missing_state(self):
        before = ({"active": "a"},
                  {"/config.json": {"sha256": "a" * 64},
                   "/state/nodes.txt": {"sha256": "d" * 64}})
        after = ({"active": "b", "dcr_sha256": "x"},
                 {"/config.json": {"sha256": "a" * 64},
                  "/state/nodes.txt": {"absent": "1"}})
        problems = push_dict.compare(before, after, "dcr", "x")
        self.assertTrue(any("nodes" in p for p in problems))


if __name__ == "__main__":
    unittest.main()

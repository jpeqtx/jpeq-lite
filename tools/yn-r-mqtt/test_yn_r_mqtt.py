#!/usr/bin/env python3
"""Offline tests for yn_r_mqtt.py.  No network beyond a loopback
fake broker on 127.0.0.1; no real message is sent anywhere.
All keys below are synthetic test values, not channel keys.

Run: python3 -m unittest test_yn_r_mqtt -v
     (from this folder)
"""

import base64
import json
import os
import socket
import struct
import sys
import tempfile
import threading
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import yn_r_mqtt as y

SYNTH_KEY = bytes(range(16, 32))          # synthetic, not a real key
SYNTH_DEFAULT = bytes(range(16))          # synthetic, not a real key
YN_R = 0x11111111
LITE = 0x22222222


def read_mqtt_packet(conn):
    header = conn.recv(1)
    if not header:
        return None, b""
    length = 0
    shift = 0
    while True:
        b = conn.recv(1)[0]
        length |= (b & 0x7F) << shift
        shift += 7
        if not b & 0x80:
            break
    body = b""
    while len(body) < length:
        chunk = conn.recv(length - len(body))
        if not chunk:
            break
        body += chunk
    return header[0], body


class FakeBroker(threading.Thread):
    """One-connection broker: CONNACK, SUBACK, capture PUBLISHes,
    then push one reply envelope (Lite -> YN_R DM text) back."""

    def __init__(self, reply_envelope, reply_topic):
        super().__init__(daemon=True)
        self.reply_envelope = reply_envelope
        self.reply_topic = reply_topic
        self.published = []       # (topic, payload)
        self.subscriptions = []
        self.sock = socket.socket()
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind(("127.0.0.1", 0))
        self.sock.listen(1)
        self.port = self.sock.getsockname()[1]

    def run(self):
        conn, _ = self.sock.accept()
        conn.settimeout(10)
        try:
            while True:
                header, body = read_mqtt_packet(conn)
                if header is None:
                    return
                ptype = header >> 4
                if ptype == 1:    # CONNECT
                    conn.sendall(b"\x20\x02\x00\x00")
                elif ptype == 8:  # SUBSCRIBE
                    pid = body[:2]
                    pos = 2
                    while pos < len(body):
                        tlen = struct.unpack(">H", body[pos:pos + 2])[0]
                        self.subscriptions.append(
                            body[pos + 2:pos + 2 + tlen].decode())
                        pos += 2 + tlen + 1
                    conn.sendall(b"\x90" + bytes([2 + len(self.subscriptions)])
                                 + pid + b"\x00" * len(self.subscriptions))
                elif ptype == 3:  # PUBLISH
                    tlen = struct.unpack(">H", body[:2])[0]
                    topic = body[2:2 + tlen].decode()
                    self.published.append((topic, body[2 + tlen:]))
                    # Reply once, after the first publish.
                    if len(self.published) == 1:
                        conn.sendall(y.mqtt_publish_packet(
                            self.reply_topic, self.reply_envelope))
                elif ptype == 12:  # PINGREQ
                    conn.sendall(b"\xd0\x00")
                elif ptype == 14:  # DISCONNECT
                    return
        except (OSError, IndexError):
            return
        finally:
            conn.close()
            self.sock.close()


class TestCodec(unittest.TestCase):
    def test_selftest_passes(self):
        self.assertEqual(y.selftest(), 0)

    def test_envelope_matches_lite_cpp_vector(self):
        # Byte-identical to firmware mesh_packet.hpp
        # build_envelope() output for the same synthetic inputs,
        # verified by compiling that header on the host
        # (2026-12-17).  want_ack off, hop_limit 3.
        ch = y.Channel("TESTCH", SYNTH_KEY)
        env = y.build_envelope(ch, YN_R, LITE, 0x12345678,
                               y.build_data_text("#EQ"), hop_limit=3)
        self.assertEqual(
            env.hex(),
            "0a220d111111111522222222181d2a098886a0e6f052516211357856"
            "341248037001780312065445535443481a09213131313131313131")

    def test_reply_decode_and_routing_ack(self):
        ch = y.Channel("TESTCH", SYNTH_KEY)
        env = y.build_envelope(ch, LITE, YN_R, 99,
                               y.build_data_text("[EQ] reply"))
        pkt = y.decode_envelope(env, [ch])
        self.assertEqual(pkt.data.payload, b"[EQ] reply")
        ack_data = (y.pb_field_varint(1, y.PORT_ROUTING)
                    + y.pb_field_bytes(2, b"")
                    + y.pb_field_fixed32(6, 0x12345678)
                    + y.pb_field_varint(9, 1))
        pkt = y.decode_envelope(
            y.build_envelope(ch, LITE, YN_R, 100, ack_data), [ch])
        self.assertEqual(pkt.data.portnum, y.PORT_ROUTING)
        self.assertEqual(y.parse_routing_error(pkt.data.payload), 0)
        self.assertEqual(pkt.data.request_id, 0x12345678)

    def test_oversize_text_rejected(self):
        ch = y.Channel("TESTCH", SYNTH_KEY)
        with self.assertRaises(y.ConfigError):
            y.build_envelope(ch, YN_R, LITE, 1,
                             y.build_data_text("x" * 300))

    def test_packet_id_persistence(self):
        with tempfile.TemporaryDirectory() as td:
            path = os.path.join(td, "packet_id.txt")
            first = y.PacketIdSource(path).take()
            second = y.PacketIdSource(path).take()
            self.assertEqual(second, first + 1)


class TestConfigImport(unittest.TestCase):
    def test_meshchat_cfg_and_send_config_h(self):
        with tempfile.TemporaryDirectory() as td:
            cfg_path = os.path.join(td, "meshchat.cfg")
            with open(cfg_path, "w") as fh:
                fh.write("host=broker.example\nport=1883\n"
                         "username=u\npassword=p\nregion=JP\n"
                         "node_id=!11111111\n"
                         "channel0=TESTCH|"
                         + base64.b64encode(SYNTH_KEY).decode() + "\n")
            json_path = os.path.join(td, "yn_r_mqtt.json")
            with open(json_path, "w") as fh:
                json.dump({"lite_node": "!22222222",
                           "send_channel": "TESTCH"}, fh)
            class Args:
                config = json_path
                from_meshchat_cfg = cfg_path
                from_send_config_h = None
                to = None
                channel = None
            cfg = y.load_config(Args())
            self.assertEqual(cfg.host, "broker.example")
            self.assertEqual(cfg.node_id, YN_R)
            self.assertEqual(cfg.lite_node, LITE)
            self.assertEqual(cfg.channel_by_name("TESTCH").key, SYNTH_KEY)
            self.assertEqual(cfg.topic("TESTCH", YN_R),
                             "msh/JP/2/e/TESTCH/!11111111")

    def test_shorthand_needs_default_key(self):
        with tempfile.TemporaryDirectory() as td:
            json_path = os.path.join(td, "yn_r_mqtt.json")
            with open(json_path, "w") as fh:
                json.dump({
                    "node": {"id": "!11111111"},
                    "lite_node": "!22222222",
                    "channels": [{"name": "TESTCH", "psk_b64":
                                  base64.b64encode(b"\x01").decode()}],
                }, fh)
            class Args:
                config = json_path
                from_meshchat_cfg = None
                from_send_config_h = None
                to = None
                channel = None
            with self.assertRaises(y.ConfigError):
                y.load_config(Args())
            with open(json_path, "w") as fh:
                json.dump({
                    "node": {"id": "!11111111"},
                    "lite_node": "!22222222",
                    "default_key_b64":
                        base64.b64encode(SYNTH_DEFAULT).decode(),
                    "channels": [{"name": "TESTCH", "psk_b64":
                                  base64.b64encode(b"\x01").decode()}],
                }, fh)
            cfg = y.load_config(Args())
            self.assertEqual(cfg.channel_by_name("TESTCH").key,
                             SYNTH_DEFAULT)


class TestFakeBrokerEndToEnd(unittest.TestCase):
    def test_send_dm_and_receive_reply(self):
        ch = y.Channel("TESTCH", SYNTH_KEY)
        reply = y.build_envelope(ch, LITE, YN_R, 4242,
                                 y.build_data_text("[EQ] M5.0 test"))
        broker = FakeBroker(reply, "msh/JP/2/e/TESTCH/!22222222")
        broker.start()
        with tempfile.TemporaryDirectory() as td:
            json_path = os.path.join(td, "yn_r_mqtt.json")
            with open(json_path, "w") as fh:
                json.dump({
                    "mqtt": {"host": "127.0.0.1", "port": broker.port,
                             "username": "u", "password": "p",
                             "topic_prefix": "msh/JP/"},
                    "node": {"id": "!11111111"},
                    "lite_node": "!22222222",
                    "channels": [{"name": "TESTCH", "psk_b64":
                                  base64.b64encode(SYNTH_KEY).decode()}],
                    "send_channel": "TESTCH",
                    "state_path": os.path.join(td, "packet_id.txt"),
                }, fh)
            rc = y.main(["--config", json_path, "--announce",
                         "--send", "#EQ", "--wait", "3"])
        self.assertEqual(rc, 0)
        self.assertIn("msh/JP/2/e/TESTCH/+", broker.subscriptions)
        self.assertIn("msh/JP/2/e/PKI/+", broker.subscriptions)
        self.assertEqual(len(broker.published), 2)  # announce + DM
        topic, payload = broker.published[1]
        self.assertEqual(topic, "msh/JP/2/e/TESTCH/!11111111")
        pkt = y.decode_envelope(payload, [ch])
        self.assertEqual(pkt.from_node, YN_R)
        self.assertEqual(pkt.to_node, LITE)
        self.assertEqual(pkt.data.payload, b"#EQ")


if __name__ == "__main__":
    unittest.main()

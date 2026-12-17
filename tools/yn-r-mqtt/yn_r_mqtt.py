#!/usr/bin/env python3
"""yn_r_mqtt.py -- YN_R (YN_Retro) virtual-node MQTT client.

Purpose: let Muse / a PC act as the MeshtastiQuest virtual node
YN_R over the Meshtastic public MQTT broker, so DM query commands
(#EQ, #WX, ...) and the #msg maintenance relay can be sent to
JPEQ Lite and its replies received, without carrying a LoRa node.

Wire format mirrors the proven workspace implementations:
  * firmware/JPEQLITE/src/send/mesh_packet.hpp -- Data protobuf
    (portnum=1, payload, bitfield field 9 = OK_TO_MQTT), AES-CTR
    nonce = packetId(u64 LE) || from(u32 LE) || 0 with the counter
    in the last 4 bytes (big-endian), channel hash =
    xor(name) ^ xor(expanded PSK), MeshPacket / ServiceEnvelope
    field numbers, via_mqtt field 14, hop_start field 15.
  * firmware/JPEQLITE/src/send/mqtt_wire.hpp -- MQTT 3.1.1
    CONNECT (clean session, keepalive 60 s), QoS 0 PUBLISH, topic
    <prefix>2/e/<channel>/<gateway node id>.
  * miyoo-meshchat/src/meshsend.{h,cpp} -- the YN_R DM uplink form
    (MeshPacket.to = recipient, channel-PSK encryption, NOT PKI),
    and src/mqtt.{h,cpp} for SUBSCRIBE / incoming PUBLISH QoS 0/1
    handling (PUBACK for QoS 1).

No secrets live in this file.  Broker host/credentials, channel
PSKs and the expanded form of a 1-byte PSK shorthand are read at
runtime from a config file (own JSON, a MeshtastiQuest
meshchat.cfg, and/or a Lite send_config.h).  See README.md in
this folder for the config schema and the known delivery limits
(JPEQ Lite itself is MQTT publish-only; a DM published here
reaches it over LoRa only if a gateway node downlinks the
channel -- that path is NOT yet verified on the real mesh).

Dependency-free: Python 3.9+ standard library only (pure-Python
AES encrypt-block for CTR; socket + optional ssl for MQTT).

Examples:
  python3 yn_r_mqtt.py --config yn_r_mqtt.json --dry-run --send '#EQ'
  python3 yn_r_mqtt.py --config yn_r_mqtt.json --announce --send '#WX' --wait 180
  python3 yn_r_mqtt.py --config yn_r_mqtt.json --msg '[[JPEQ]] test' --wait 60
  python3 yn_r_mqtt.py --config yn_r_mqtt.json --listen --wait 300
  python3 yn_r_mqtt.py --selftest
"""

from __future__ import annotations

import argparse
import base64
import json
import os
import re
import secrets
import socket
import ssl
import struct
import sys
import time
from dataclasses import dataclass, field

BROADCAST = 0xFFFFFFFF
PORT_TEXT = 1
PORT_NODEINFO = 4
PORT_ROUTING = 5
MAX_CIPHER_LEN = 255 - 16  # LoRa air packet budget minus 16-byte header


class ConfigError(Exception):
    pass


# ------------------------------------------------------------------ AES
# Encrypt-only AES-128/256, S-box computed at first use exactly as
# in mesh_packet.hpp (GF(2^8) inverse + affine transform), so there
# is no 256-entry table to mistype.  CTR mode is symmetric, so the
# encrypt primitive both encrypts and decrypts.

def _xtime(x: int) -> int:
    return ((x << 1) ^ (0x1B if x & 0x80 else 0x00)) & 0xFF


def _gf_mul(a: int, b: int) -> int:
    r = 0
    while b:
        if b & 1:
            r ^= a
        a = _xtime(a)
        b >>= 1
    return r


_SBOX: list[int] | None = None


def _sbox() -> list[int]:
    global _SBOX
    if _SBOX is None:
        box = []
        for i in range(256):
            inv = 0
            if i:
                for j in range(1, 256):
                    if _gf_mul(i, j) == 1:
                        inv = j
                        break
            s = inv
            for shift in (1, 2, 3, 4):
                s ^= ((inv << shift) | (inv >> (8 - shift))) & 0xFF
            box.append((s ^ 0x63) & 0xFF)
        _SBOX = box
    return _SBOX


class AesEncrypt:
    def __init__(self, key: bytes):
        if len(key) not in (16, 32):
            raise ValueError("AES key must be 16 or 32 bytes")
        sbox = _sbox()
        nk = len(key) // 4
        self._nr = nk + 6
        rk = bytearray(key)
        rcon = 1
        for i in range(nk, 4 * (self._nr + 1)):
            t = list(rk[4 * (i - 1):4 * i])
            if i % nk == 0:
                t = [sbox[t[1]] ^ rcon, sbox[t[2]], sbox[t[3]], sbox[t[0]]]
                rcon = _xtime(rcon)
            elif nk > 6 and i % nk == 4:
                t = [sbox[b] for b in t]
            for j in range(4):
                rk.append(rk[4 * (i - nk) + j] ^ t[j])
        self._rk = bytes(rk)

    def encrypt_block(self, block: bytes) -> bytes:
        sbox = _sbox()
        s = [block[i] ^ self._rk[i] for i in range(16)]

        def sub_shift(state: list[int]) -> list[int]:
            # State is column-major: s[col*4+row]. SubBytes+ShiftRows.
            return [sbox[state[((col + row) % 4) * 4 + row]]
                    for col in range(4) for row in range(4)]

        def mix_columns(state: list[int]) -> list[int]:
            out = list(state)
            for col in range(4):
                a = state[col * 4:col * 4 + 4]
                t = a[0] ^ a[1] ^ a[2] ^ a[3]
                out[col * 4 + 0] = a[0] ^ t ^ _xtime(a[0] ^ a[1])
                out[col * 4 + 1] = a[1] ^ t ^ _xtime(a[1] ^ a[2])
                out[col * 4 + 2] = a[2] ^ t ^ _xtime(a[2] ^ a[3])
                out[col * 4 + 3] = a[3] ^ t ^ _xtime(a[3] ^ a[0])
            return out

        for rnd in range(1, self._nr):
            s = mix_columns(sub_shift(s))
            s = [s[i] ^ self._rk[16 * rnd + i] for i in range(16)]
        s = sub_shift(s)
        return bytes(s[i] ^ self._rk[16 * self._nr + i] for i in range(16))

    def ctr_crypt(self, nonce: bytes, data: bytes) -> bytes:
        """AES-CTR, Meshtastic counter layout: only the last 4 nonce
        bytes (big-endian) count up (mesh_packet.hpp ctr_crypt)."""
        counter = bytearray(nonce)
        out = bytearray()
        for off in range(0, len(data), 16):
            stream = self.encrypt_block(bytes(counter))
            chunk = data[off:off + 16]
            out += bytes(c ^ stream[i] for i, c in enumerate(chunk))
            tail = (int.from_bytes(counter[12:16], "big") + 1) & 0xFFFFFFFF
            counter[12:16] = tail.to_bytes(4, "big")
        return bytes(out)


def mesh_nonce(packet_id: int, from_node: int) -> bytes:
    return (struct.pack("<Q", packet_id) + struct.pack("<I", from_node)
            + b"\x00\x00\x00\x00")


# ------------------------------------------------------- PSK / channel
def expand_psk(psk_b64: str, default_key: bytes | None) -> bytes | None:
    """Mirror of mesh_packet.hpp expand_psk / Channels::getKey.

    Returns the expanded key, or None for an explicit no-encryption
    channel (1-byte index 0).  A 1-byte shorthand index >= 1 expands
    against the Meshtastic default key, whose bytes are NOT in this
    file: supply them via config "default_key_b64" (see README.md).
    Raises ConfigError when that is missing.
    """
    if not psk_b64:
        raise ConfigError("empty PSK in config (channel not configured)")
    try:
        raw = base64.b64decode(psk_b64, validate=False)
    except Exception as exc:
        raise ConfigError(f"PSK is not valid base64: {exc}") from exc
    if len(raw) <= 1:
        if not raw or raw[0] == 0:
            return None  # explicit plaintext channel
        if not default_key or len(default_key) != 16:
            raise ConfigError(
                "channel PSK is a 1-byte shorthand; set "
                '"default_key_b64" in the config to the expanded '
                "16-byte Meshtastic default key (base64). It is "
                "documented in mesh_packet.hpp default_psk() / "
                "miyoo-meshchat meshtastic.h DEFAULT_KEY; it is "
                "deliberately not embedded in this script.")
        key = bytearray(default_key)
        key[15] = (key[15] + raw[0] - 1) & 0xFF
        return bytes(key)
    if len(raw) in (16, 32):
        return raw
    # Other lengths: zero-pad/truncate to 16 (Python JPEQ form).
    return (raw + b"\x00" * 16)[:16]


def channel_hash(name: str, key: bytes | None) -> int:
    h = 0
    for b in name.encode():
        h ^= b
    for b in (key or b""):
        h ^= b
    return h & 0xFF


@dataclass
class Channel:
    name: str
    key: bytes | None  # None = plaintext channel
    hash: int = 0

    def __post_init__(self):
        self.hash = channel_hash(self.name, self.key)

    def crypt(self, packet_id: int, from_node: int, data: bytes) -> bytes:
        if self.key is None:
            return data
        return AesEncrypt(self.key).ctr_crypt(
            mesh_nonce(packet_id, from_node), data)


# ------------------------------------------------------------ protobuf
def pb_varint(value: int) -> bytes:
    out = bytearray()
    while True:
        b = value & 0x7F
        value >>= 7
        if value:
            out.append(b | 0x80)
        else:
            out.append(b)
            return bytes(out)


def pb_field_varint(number: int, value: int) -> bytes:
    return pb_varint(number << 3) + pb_varint(value)


def pb_field_bytes(number: int, data: bytes) -> bytes:
    return pb_varint((number << 3) | 2) + pb_varint(len(data)) + data


def pb_field_string(number: int, text: str) -> bytes:
    return pb_field_bytes(number, text.encode())


def pb_field_fixed32(number: int, value: int) -> bytes:
    return pb_varint((number << 3) | 5) + struct.pack("<I", value & 0xFFFFFFFF)


@dataclass
class PbField:
    number: int
    wire: int
    varint: int = 0
    data: bytes = b""


def pb_parse(buf: bytes) -> list[PbField] | None:
    """Parse protobuf fields; None if the buffer does not parse
    cleanly to the end (mesh_rx.hpp pb_next semantics)."""
    fields: list[PbField] = []
    pos = 0

    def read_varint() -> int | None:
        nonlocal pos
        value = 0
        shift = 0
        while pos < len(buf) and shift < 64:
            b = buf[pos]
            pos += 1
            value |= (b & 0x7F) << shift
            if not b & 0x80:
                return value
            shift += 7
        return None

    while pos < len(buf):
        tag = read_varint()
        if tag is None:
            return None
        number, wire = tag >> 3, tag & 7
        if wire == 0:
            v = read_varint()
            if v is None:
                return None
            fields.append(PbField(number, wire, varint=v))
        elif wire == 2:
            length = read_varint()
            if length is None or length > len(buf) - pos:
                return None
            fields.append(PbField(number, wire,
                                  data=buf[pos:pos + length]))
            pos += length
        elif wire == 5:
            if len(buf) - pos < 4:
                return None
            fields.append(PbField(number, wire, data=buf[pos:pos + 4]))
            pos += 4
        elif wire == 1:
            if len(buf) - pos < 8:
                return None
            fields.append(PbField(number, wire, data=buf[pos:pos + 8]))
            pos += 8
        else:
            return None
    return fields


def _fixed32_value(f: PbField) -> int:
    if f.wire == 5 and len(f.data) == 4:
        return struct.unpack("<I", f.data)[0]
    return f.varint & 0xFFFFFFFF


# --------------------------------------------------------- Data / User
def build_data_text(text: str) -> bytes:
    """Data{portnum=1, payload=text, bitfield(9)=OK_TO_MQTT}
    (mesh_packet.hpp build_data_text)."""
    return (pb_field_varint(1, PORT_TEXT)
            + pb_field_string(2, text)
            + pb_field_varint(9, 1))


def build_data_nodeinfo(node_id: str, long_name: str, short_name: str,
                        want_response: bool = False,
                        dest: int = 0, source: int = 0) -> bytes:
    """Data{portnum=4, payload=User{id,long_name,short_name,
    is_unmessagable=false explicit}}; a directed request adds
    want_response(3)/dest(4)/source(5) (meshsend encodeDataRequest).
    No public_key is carried, so JPEQ Lite keeps no PKI key for
    YN_R and answers with a plain channel DM (MQTT copy included),
    which this client can decrypt."""
    user = (pb_field_string(1, node_id)
            + pb_field_string(2, long_name)
            + pb_field_string(3, short_name)
            + pb_field_varint(7, 0)   # role = CLIENT (explicit)
            + pb_field_varint(9, 0))  # is_unmessagable = false
    out = pb_field_varint(1, PORT_NODEINFO) + pb_field_bytes(2, user)
    if want_response:
        out += pb_field_varint(3, 1)
        out += pb_field_fixed32(4, dest)
        out += pb_field_fixed32(5, source)
    out += pb_field_varint(9, 1)
    return out


@dataclass
class DataMsg:
    portnum: int = 0
    payload: bytes = b""
    want_response: bool = False
    request_id: int = 0
    reply_id: int = 0


def parse_data(buf: bytes) -> DataMsg | None:
    fields = pb_parse(buf)
    if fields is None:
        return None
    msg = DataMsg()
    have_port = False
    for f in fields:
        if f.number == 1 and f.wire == 0:
            msg.portnum = f.varint
            have_port = True
        elif f.number == 2 and f.wire == 2:
            msg.payload = f.data
        elif f.number == 3 and f.wire == 0:
            msg.want_response = f.varint != 0
        elif f.number == 6:
            msg.request_id = _fixed32_value(f)
        elif f.number == 7:
            msg.reply_id = _fixed32_value(f)
    return msg if have_port else None


def parse_user(buf: bytes) -> dict:
    fields = pb_parse(buf) or []
    user = {"id": "", "long_name": "", "short_name": "",
            "has_public_key": False}
    for f in fields:
        if f.wire == 2 and f.number == 1:
            user["id"] = f.data.decode("utf-8", "replace")
        elif f.wire == 2 and f.number == 2:
            user["long_name"] = f.data.decode("utf-8", "replace")
        elif f.wire == 2 and f.number == 3:
            user["short_name"] = f.data.decode("utf-8", "replace")
        elif f.wire == 2 and f.number == 8 and len(f.data) == 32:
            user["has_public_key"] = True
    return user


def parse_routing_error(buf: bytes) -> int:
    """Routing error_reason is field 3 (0 = NONE = ACK)."""
    fields = pb_parse(buf)
    if fields is None:
        return -1
    legacy = None
    for f in fields:
        if f.number == 3 and f.wire == 0:
            return f.varint
        if f.number == 1 and f.wire == 0:
            legacy = f.varint
    return legacy if legacy is not None else 0


# ------------------------------------------------------------- envelope
def node_id_string(node: int) -> str:
    return "!%08x" % (node & 0xFFFFFFFF)


def parse_node_id(text: str) -> int:
    s = text.strip()
    if s.startswith("!"):
        s = s[1:]
    if not s or len(s) > 8:
        raise ConfigError(f"bad node id: {text!r} (want !xxxxxxxx)")
    try:
        return int(s, 16)
    except ValueError:
        raise ConfigError(f"bad node id: {text!r} (want !xxxxxxxx)")


def build_envelope(channel: Channel, from_node: int, to_node: int,
                   packet_id: int, data: bytes, hop_limit: int = 3,
                   want_ack: bool = False) -> bytes:
    """ServiceEnvelope wrapping channel-encrypted Data
    (mesh_packet.hpp build_envelope + want_ack field 10 as in
    build_pki_envelope / build_relay_envelope)."""
    if len(data) > MAX_CIPHER_LEN:
        raise ConfigError(
            f"message too long: Data is {len(data)} bytes, LoRa "
            f"budget is {MAX_CIPHER_LEN}; shorten the text")
    cipher = channel.crypt(packet_id, from_node, data)
    mp = (pb_field_fixed32(1, from_node)
          + pb_field_fixed32(2, to_node)
          + pb_field_varint(3, channel.hash)
          + pb_field_bytes(5, cipher)
          + pb_field_fixed32(6, packet_id)
          + pb_field_varint(9, hop_limit))
    if want_ack:
        mp += pb_field_varint(10, 1)
    mp += pb_field_varint(14, 1)               # via_mqtt
    mp += pb_field_varint(15, hop_limit)       # hop_start
    return (pb_field_bytes(1, mp)
            + pb_field_string(2, channel.name)
            + pb_field_string(3, node_id_string(from_node)))


@dataclass
class RxPacket:
    from_node: int = 0
    to_node: int = 0
    channel_hash: int = 0
    packet_id: int = 0
    hop_limit: int = 0
    want_ack: bool = False
    via_mqtt: bool = False
    pki_encrypted: bool = False
    channel_id: str = ""
    gateway_id: str = ""
    data: DataMsg | None = None
    note: str = ""  # why data is None (PKI / unknown channel / ...)


def decode_envelope(buf: bytes, channels: list[Channel]) -> RxPacket | None:
    fields = pb_parse(buf)
    if fields is None:
        return None
    pkt = RxPacket()
    mp_buf = None
    for f in fields:
        if f.number == 1 and f.wire == 2:
            mp_buf = f.data
        elif f.number == 2 and f.wire == 2:
            pkt.channel_id = f.data.decode("utf-8", "replace")
        elif f.number == 3 and f.wire == 2:
            pkt.gateway_id = f.data.decode("utf-8", "replace")
    if mp_buf is None:
        return None
    mp = pb_parse(mp_buf)
    if mp is None:
        return None
    cipher = None
    decoded = None
    for f in mp:
        if f.number == 1:
            pkt.from_node = _fixed32_value(f)
        elif f.number == 2:
            pkt.to_node = _fixed32_value(f)
        elif f.number == 3 and f.wire == 0:
            pkt.channel_hash = f.varint & 0xFF
        elif f.number == 4 and f.wire == 2:
            decoded = f.data
        elif f.number == 5 and f.wire == 2:
            cipher = f.data
        elif f.number == 6:
            pkt.packet_id = _fixed32_value(f)
        elif f.number == 9 and f.wire == 0:
            pkt.hop_limit = f.varint
        elif f.number == 10 and f.wire == 0:
            pkt.want_ack = f.varint != 0
        elif f.number == 14 and f.wire == 0:
            pkt.via_mqtt = f.varint != 0
        elif f.number == 17 and f.wire == 0:
            pkt.pki_encrypted = f.varint != 0
    if decoded is not None:
        pkt.data = parse_data(decoded)
        if pkt.data is None:
            pkt.note = "decoded Data did not parse"
        return pkt
    if cipher is None:
        pkt.note = "no encrypted/decoded payload"
        return pkt
    if pkt.pki_encrypted or pkt.channel_id == "PKI" or pkt.channel_hash == 0:
        pkt.note = ("PKI-encrypted (no PKI private key in this "
                    "client; see README.md)")
        return pkt
    # Prefer the channel named by the envelope, then hash match.
    candidates = [c for c in channels if c.name == pkt.channel_id]
    candidates += [c for c in channels
                   if c.hash == pkt.channel_hash and c not in candidates]
    for ch in candidates:
        plain = ch.crypt(pkt.packet_id, pkt.from_node, cipher)
        data = parse_data(plain)
        if data is not None and data.portnum in (
                PORT_TEXT, PORT_NODEINFO, PORT_ROUTING):
            pkt.data = data
            return pkt
    pkt.note = (f"cannot decrypt (channel_id={pkt.channel_id!r} "
                f"hash=0x{pkt.channel_hash:02x}; key not in config?)")
    return pkt


# ----------------------------------------------------------------- MQTT
# Minimal MQTT 3.1.1 codec/client, mirroring mqtt_wire.hpp (CONNECT /
# PUBLISH QoS 0) and miyoo-meshchat mqtt.cpp (SUBSCRIBE QoS 0,
# incoming PUBLISH QoS 0/1 with PUBACK, 1 MB packet cap).

def mqtt_remaining_length(length: int) -> bytes:
    out = bytearray()
    while True:
        b = length % 128
        length //= 128
        if length:
            b |= 0x80
        out.append(b)
        if not length:
            return bytes(out)


def mqtt_utf8(text: str) -> bytes:
    raw = text.encode()
    return struct.pack(">H", len(raw)) + raw


def mqtt_connect_packet(client_id: str, username: str, password: str,
                        keepalive_sec: int = 60) -> bytes:
    body = mqtt_utf8("MQTT") + bytes([0x04])  # protocol level 3.1.1
    flags = 0x02  # clean session
    if username:
        flags |= 0x80 | 0x40
    body += bytes([flags]) + struct.pack(">H", keepalive_sec)
    body += mqtt_utf8(client_id)
    if username:
        body += mqtt_utf8(username) + mqtt_utf8(password)
    return b"\x10" + mqtt_remaining_length(len(body)) + body


def mqtt_publish_packet(topic: str, payload: bytes) -> bytes:
    body = mqtt_utf8(topic) + payload
    return b"\x30" + mqtt_remaining_length(len(body)) + body


def mqtt_subscribe_packet(packet_id: int, topics: list[str]) -> bytes:
    body = struct.pack(">H", packet_id)
    for topic in topics:
        body += mqtt_utf8(topic) + b"\x00"  # QoS 0
    return b"\x82" + mqtt_remaining_length(len(body)) + body


def mqtt_puback_packet(packet_id: int) -> bytes:
    return b"\x40\x02" + struct.pack(">H", packet_id)


class MqttError(Exception):
    pass


class MqttClient:
    def __init__(self, host: str, port: int, use_tls: bool,
                 username: str, password: str, client_id: str,
                 keepalive_sec: int = 60, timeout_sec: float = 15.0):
        self.host, self.port, self.use_tls = host, port, use_tls
        self.username, self.password = username, password
        self.client_id = client_id
        self.keepalive_sec = keepalive_sec
        self.timeout_sec = timeout_sec
        self._sock: socket.socket | None = None
        self._buf = bytearray()
        self._last_send = 0.0
        self._next_pid = 1

    def connect(self) -> None:
        raw = socket.create_connection((self.host, self.port),
                                       timeout=self.timeout_sec)
        if self.use_tls:
            ctx = ssl.create_default_context()
            raw = ctx.wrap_socket(raw, server_hostname=self.host)
        raw.settimeout(self.timeout_sec)
        self._sock = raw
        self._send(mqtt_connect_packet(self.client_id, self.username,
                                       self.password,
                                       self.keepalive_sec))
        ptype, _flags, body = self._read_packet(self.timeout_sec)
        if ptype != 2 or len(body) < 2:  # CONNACK
            raise MqttError(f"expected CONNACK, got packet type {ptype}")
        if body[1] != 0:
            raise MqttError(f"broker refused CONNECT, return code "
                            f"{body[1]} (check username/password)")

    def subscribe(self, topics: list[str]) -> None:
        pid = self._alloc_pid()
        self._send(mqtt_subscribe_packet(pid, topics))
        deadline = time.monotonic() + self.timeout_sec
        while time.monotonic() < deadline:
            ptype, _flags, body = self._read_packet(
                max(0.1, deadline - time.monotonic()))
            if ptype == 9:  # SUBACK
                if len(body) >= 2 and struct.unpack(">H", body[:2])[0] == pid:
                    if any(rc == 0x80 for rc in body[2:]):
                        raise MqttError("broker rejected a subscription")
                    return
            elif ptype == 3:
                self._handle_publish(_flags, body)  # early traffic
        raise MqttError("broker did not answer SUBSCRIBE")

    def publish(self, topic: str, payload: bytes) -> None:
        self._send(mqtt_publish_packet(topic, payload))

    def _alloc_pid(self) -> int:
        pid = self._next_pid
        self._next_pid = pid % 0xFFFF + 1
        return pid

    def _send(self, packet: bytes) -> None:
        assert self._sock is not None
        self._sock.sendall(packet)
        self._last_send = time.monotonic()

    def _fill(self, timeout: float) -> bool:
        assert self._sock is not None
        self._sock.settimeout(max(0.05, timeout))
        try:
            chunk = self._sock.recv(65536)
        except (socket.timeout, TimeoutError):
            return False
        if not chunk:
            raise MqttError("broker closed the connection")
        self._buf += chunk
        return True

    def _read_packet(self, timeout: float) -> tuple[int, int, bytes]:
        deadline = time.monotonic() + timeout
        while True:
            if len(self._buf) >= 2:
                # Decode remaining length.
                length = 0
                shift = 0
                idx = 1
                complete = False
                while idx < len(self._buf) and idx <= 5:
                    b = self._buf[idx]
                    idx += 1
                    length |= (b & 0x7F) << shift
                    shift += 7
                    if not b & 0x80:
                        complete = True
                        break
                if complete:
                    if length > 1024 * 1024:
                        raise MqttError("oversize MQTT packet from broker")
                    if len(self._buf) >= idx + length:
                        header = self._buf[0]
                        body = bytes(self._buf[idx:idx + length])
                        del self._buf[:idx + length]
                        return header >> 4, header & 0x0F, body
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise MqttError("timed out waiting for broker packet")
            self._fill(min(remaining, 1.0))

    def _handle_publish(self, flags: int, body: bytes):
        qos = (flags >> 1) & 0x03
        if qos >= 2 or len(body) < 2:
            raise MqttError("unsupported incoming PUBLISH")
        tlen = struct.unpack(">H", body[:2])[0]
        topic = body[2:2 + tlen].decode("utf-8", "replace")
        pos = 2 + tlen
        if qos == 1:
            pid = struct.unpack(">H", body[pos:pos + 2])[0]
            pos += 2
            self._send(mqtt_puback_packet(pid))
        return topic, body[pos:]

    def poll(self, timeout: float):
        """Wait up to timeout seconds; return (topic, payload) for
        one incoming PUBLISH, or None.  Sends PINGREQ when the
        connection has been outbound-idle for keepalive/2."""
        deadline = time.monotonic() + timeout
        while True:
            idle = time.monotonic() - self._last_send
            if idle > max(5.0, self.keepalive_sec / 2):
                self._send(b"\xc0\x00")  # PINGREQ
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                return None
            try:
                ptype, flags, body = self._read_packet(
                    min(remaining, 1.0))
            except MqttError as exc:
                if "timed out" in str(exc):
                    continue
                raise
            if ptype == 3:  # PUBLISH
                return self._handle_publish(flags, body)
            # PINGRESP (13) and anything else: ignore.

    def close(self) -> None:
        if self._sock is not None:
            try:
                self._send(b"\xe0\x00")  # DISCONNECT
            except OSError:
                pass
            try:
                self._sock.close()
            except OSError:
                pass
            self._sock = None


# --------------------------------------------------------------- config
@dataclass
class Config:
    host: str = ""
    port: int = 1883
    tls: bool = False
    username: str = ""
    password: str = ""
    topic_prefix: str = "msh/JP/"
    keepalive_sec: int = 60
    node_id: int = 0
    long_name: str = "YN_Retro"
    short_name: str = "YN_R"
    lite_node: int = 0
    channels: list[Channel] = field(default_factory=list)
    send_channel: str = ""
    hop_limit: int = 3
    state_path: str = ""

    def channel_by_name(self, name: str) -> Channel:
        for ch in self.channels:
            if ch.name == name:
                return ch
        raise ConfigError(
            f"channel {name!r} not in config "
            f"(have: {[c.name for c in self.channels]})")

    def topic(self, channel_name: str, gateway_node: int) -> str:
        prefix = self.topic_prefix
        if prefix and not prefix.endswith("/"):
            prefix += "/"
        return (f"{prefix}2/e/{channel_name}/"
                f"{node_id_string(gateway_node)}")

    def subscribe_topics(self) -> list[str]:
        topics = []
        prefix = self.topic_prefix
        if prefix and not prefix.endswith("/"):
            prefix += "/"
        for ch in self.channels:
            topics.append(f"{prefix}2/e/{ch.name}/+")
        # PKI replies (Lite publishes them here if it ever holds a
        # key for YN_R); we can only report them, not decrypt.
        topics.append(f"{prefix}2/e/PKI/+")
        return topics


def _apply_json(cfg: Config, raw: dict, default_key_holder: dict) -> None:
    mqtt = raw.get("mqtt", {})
    cfg.host = mqtt.get("host", cfg.host) or cfg.host
    cfg.port = int(mqtt.get("port", cfg.port))
    cfg.tls = bool(mqtt.get("tls", cfg.tls))
    cfg.username = mqtt.get("username", cfg.username) or cfg.username
    cfg.password = mqtt.get("password", cfg.password) or cfg.password
    cfg.topic_prefix = mqtt.get("topic_prefix", cfg.topic_prefix)
    cfg.keepalive_sec = int(mqtt.get("keepalive_sec", cfg.keepalive_sec))
    node = raw.get("node", {})
    if node.get("id"):
        cfg.node_id = parse_node_id(str(node["id"]))
    cfg.long_name = node.get("long_name", cfg.long_name)
    cfg.short_name = node.get("short_name", cfg.short_name)
    if raw.get("lite_node"):
        cfg.lite_node = parse_node_id(str(raw["lite_node"]))
    if raw.get("default_key_b64"):
        try:
            default_key_holder["key"] = base64.b64decode(
                raw["default_key_b64"])
        except Exception as exc:
            raise ConfigError(f"default_key_b64 is not base64: {exc}")
    for entry in raw.get("channels", []):
        name = entry.get("name", "")
        psk = entry.get("psk_b64", "")
        if not name:
            continue
        if not psk:
            continue  # placeholder entry in the example config
        key = expand_psk(psk, default_key_holder.get("key"))
        cfg.channels = [c for c in cfg.channels if c.name != name]
        cfg.channels.append(Channel(name, key))
    cfg.send_channel = raw.get("send_channel", cfg.send_channel)
    cfg.hop_limit = int(raw.get("hop_limit", cfg.hop_limit))
    cfg.state_path = raw.get("state_path", cfg.state_path)


def _apply_meshchat_cfg(cfg: Config, path: str,
                        default_key_holder: dict) -> None:
    """MeshtastiQuest meshchat.cfg: key=value lines; host/port/
    username/password/region/node_id and channel<N>=Name|PSK
    (miyoo-meshchat/src/main.cpp config parser)."""
    with open(path, encoding="utf-8", errors="replace") as fh:
        for line in fh:
            line = line.strip()
            if not line or line.startswith("#") or "=" not in line:
                continue
            key, _, val = line.partition("=")
            key, val = key.strip(), val.strip()
            if key == "host" and val:
                cfg.host = val
            elif key == "port" and val:
                cfg.port = int(val)
            elif key == "username":
                cfg.username = val
            elif key == "password":
                cfg.password = val
            elif key == "region" and val:
                cfg.topic_prefix = f"msh/{val}/"
            elif key == "node_id" and val:
                cfg.node_id = parse_node_id(val)
            elif key == "node_name" and val:
                cfg.long_name = val
            elif key == "node_short" and val:
                cfg.short_name = val
            elif re.fullmatch(r"(channel|slot)\d+", key) and "|" in val:
                name, _, psk = val.partition("|")
                name, psk = name.strip(), psk.strip()
                if name and psk:
                    k = expand_psk(psk, default_key_holder.get("key"))
                    cfg.channels = [c for c in cfg.channels
                                    if c.name != name]
                    cfg.channels.append(Channel(name, k))


def _apply_send_config_h(cfg: Config, path: str,
                         default_key_holder: dict) -> None:
    """Lite send_config.h: #define JPEQ_MQTT_* / JPEQ_MESH_* lines.
    Values are used, never printed."""
    defines: dict[str, str] = {}
    pattern = re.compile(
        r'^\s*#define\s+(\w+)\s+(?:"([^"]*)"|(\S+))', re.M)
    with open(path, encoding="utf-8", errors="replace") as fh:
        for m in pattern.finditer(fh.read()):
            defines[m.group(1)] = m.group(2) if m.group(2) is not None \
                else m.group(3)
    if defines.get("JPEQ_MQTT_HOST"):
        cfg.host = defines["JPEQ_MQTT_HOST"]
    if defines.get("JPEQ_MQTT_PORT"):
        cfg.port = int(defines["JPEQ_MQTT_PORT"])
    if defines.get("JPEQ_MQTT_TLS"):
        cfg.tls = defines["JPEQ_MQTT_TLS"] not in ("0", "")
    if defines.get("JPEQ_MQTT_USER"):
        cfg.username = defines["JPEQ_MQTT_USER"]
    if defines.get("JPEQ_MQTT_PASS"):
        cfg.password = defines["JPEQ_MQTT_PASS"]
    if defines.get("JPEQ_MQTT_TOPIC_PREFIX"):
        cfg.topic_prefix = defines["JPEQ_MQTT_TOPIC_PREFIX"]
    name = defines.get("JPEQ_MESH_CHANNEL_NAME")
    psk = defines.get("JPEQ_MESH_CHANNEL_KEY")
    if name and psk:
        k = expand_psk(psk, default_key_holder.get("key"))
        cfg.channels = [c for c in cfg.channels if c.name != name]
        cfg.channels.append(Channel(name, k))
        if not cfg.send_channel:
            cfg.send_channel = name


def load_config(args) -> Config:
    cfg = Config()
    holder: dict = {}
    # Imported existing configs first; own JSON overrides them.
    # default_key_b64 may live in the JSON, so read it first for
    # PSK-shorthand expansion, then apply everything in order.
    json_raw = None
    if args.config:
        with open(args.config, encoding="utf-8") as fh:
            json_raw = json.load(fh)
        if json_raw.get("default_key_b64"):
            holder["key"] = base64.b64decode(json_raw["default_key_b64"])
    if args.from_meshchat_cfg:
        _apply_meshchat_cfg(cfg, args.from_meshchat_cfg, holder)
    if args.from_send_config_h:
        _apply_send_config_h(cfg, args.from_send_config_h, holder)
    if json_raw is not None:
        _apply_json(cfg, json_raw, holder)
    if args.to:
        cfg.lite_node = parse_node_id(args.to)
    if args.channel:
        cfg.send_channel = args.channel
    if not cfg.send_channel and cfg.channels:
        cfg.send_channel = cfg.channels[0].name
    return cfg


def validate_config(cfg: Config, need_broker: bool) -> None:
    problems = []
    if need_broker and not cfg.host:
        problems.append("mqtt.host is empty")
    if not cfg.node_id:
        problems.append(
            "node.id is empty (YN_R node number; copy node_id from "
            "the Flip meshchat.cfg, or choose one and allowlist it "
            "on Lite for #msg -- see README.md)")
    if not cfg.lite_node:
        problems.append("lite_node is empty (JPEQ Lite node number)")
    if not cfg.channels:
        problems.append("no channel with a PSK in config")
    if problems:
        raise ConfigError("; ".join(problems))


# ----------------------------------------------------------- packet ids
class PacketIdSource:
    """Persisted strictly-increasing packet ids (MeshtastiQuest
    PacketIdSource rule: a repeated (sender, id) is deduped away).
    Seeded randomly on first use.  If the same YN_R node number is
    also used by the Flip app, do not run both senders at once:
    their cursors are independent and could eventually collide."""

    def __init__(self, state_path: str):
        self.state_path = state_path
        self.next_id = 0
        if state_path and os.path.exists(state_path):
            try:
                with open(state_path, encoding="utf-8") as fh:
                    self.next_id = int(fh.read().strip()) & 0xFFFFFFFF
            except (OSError, ValueError):
                self.next_id = 0
        if not self.next_id:
            self.next_id = secrets.randbits(31) or 1

    def take(self) -> int:
        pid = self.next_id
        self.next_id = pid + 1
        if self.next_id > 0xFFFFFFFF:
            self.next_id = 1
        if self.state_path:
            directory = os.path.dirname(os.path.abspath(self.state_path))
            os.makedirs(directory, exist_ok=True)
            tmp = self.state_path + ".tmp"
            with open(tmp, "w", encoding="utf-8") as fh:
                fh.write(str(self.next_id))
            os.replace(tmp, self.state_path)
        return pid


def default_state_path(cfg: Config) -> str:
    if cfg.state_path:
        return os.path.expanduser(cfg.state_path)
    base = os.environ.get("XDG_STATE_HOME") or os.path.expanduser(
        "~/.local/state")
    return os.path.join(base, "yn-r-mqtt", "packet_id.txt")


# -------------------------------------------------------------- display
def describe_packet(pkt: RxPacket, my_node: int) -> str | None:
    stamp = time.strftime("%H:%M:%S")
    direction = "DM" if pkt.to_node == my_node else (
        "BC" if pkt.to_node == BROADCAST else "->" + node_id_string(pkt.to_node))
    head = (f"[{stamp}] {direction} from={node_id_string(pkt.from_node)} "
            f"ch={pkt.channel_id or '?'} id={pkt.packet_id:08x}")
    if pkt.data is None:
        return f"{head} undecryptable: {pkt.note}"
    if pkt.data.portnum == PORT_TEXT:
        text = pkt.data.payload.decode("utf-8", "replace")
        return f"{head} TEXT: {text}"
    if pkt.data.portnum == PORT_NODEINFO:
        user = parse_user(pkt.data.payload)
        return (f"{head} NODEINFO {user['long_name']} "
                f"({user['short_name']}) {user['id']}"
                f"{' key=yes' if user['has_public_key'] else ''}"
                f"{' want_response' if pkt.data.want_response else ''}")
    if pkt.data.portnum == PORT_ROUTING:
        err = parse_routing_error(pkt.data.payload)
        label = "ACK" if err == 0 else f"NAK error={err}"
        return (f"{head} ROUTING {label} "
                f"request_id={pkt.data.request_id:08x}")
    return f"{head} portnum={pkt.data.portnum} len={len(pkt.data.payload)}"


# -------------------------------------------------------------- selftest
def selftest() -> int:
    checks = []

    def check(name: str, cond: bool):
        checks.append((name, cond))
        print(f"{'ok' if cond else 'FAIL'} - {name}")

    # FIPS-197 AES-128 / AES-256 known-answer vectors (public).
    check("AES-128 FIPS-197",
          AesEncrypt(bytes(range(16))).encrypt_block(
              bytes.fromhex("00112233445566778899aabbccddeeff")).hex()
          == "69c4e0d86a7b0430d8cdb78070b4c55a")
    check("AES-256 FIPS-197",
          AesEncrypt(bytes(range(32))).encrypt_block(
              bytes.fromhex("00112233445566778899aabbccddeeff")).hex()
          == "8ea2b7ca516745bfeafc49904b496089")
    # NIST SP 800-38A CTR-AES128 first block (public vector); our
    # counter increments only the last 4 bytes, which matches here.
    aes = AesEncrypt(bytes.fromhex("2b7e151628aed2a6abf7158809cf4f3c"))
    check("AES-CTR NIST SP800-38A block 1",
          aes.ctr_crypt(bytes.fromhex("f0f1f2f3f4f5f6f7f8f9fafbfcfdfeff"),
                        bytes.fromhex("6bc1bee22e409f96e93d7e117393172a")
                        ).hex() == "874d6191b620e3261bef6864990db6ce")
    # PSK shorthand expansion against a synthetic default key.
    synthetic_default = bytes(range(16))
    expanded = expand_psk(base64.b64encode(b"\x02").decode(),
                          synthetic_default)
    check("PSK shorthand expansion (synthetic key)",
          expanded == synthetic_default[:15]
          + bytes([(synthetic_default[15] + 1) & 0xFF]))
    check("PSK index 0 = plaintext",
          expand_psk(base64.b64encode(b"\x00").decode(),
                     synthetic_default) is None)
    try:
        expand_psk(base64.b64encode(b"\x01").decode(), None)
        check("PSK shorthand without default key is an error", False)
    except ConfigError:
        check("PSK shorthand without default key is an error", True)
    # Envelope build -> decode round trip with a synthetic key.
    ch = Channel("TESTCH", bytes(range(16, 32)))
    env = build_envelope(ch, 0x11111111, 0x22222222, 0x12345678,
                         build_data_text("#EQ"), hop_limit=3,
                         want_ack=True)
    pkt = decode_envelope(env, [ch])
    check("envelope round trip",
          pkt is not None and pkt.from_node == 0x11111111
          and pkt.to_node == 0x22222222
          and pkt.packet_id == 0x12345678 and pkt.want_ack
          and pkt.via_mqtt and pkt.data is not None
          and pkt.data.payload == b"#EQ")
    check("channel hash matches xor definition",
          ch.hash == channel_hash("TESTCH", bytes(range(16, 32))))
    wrong = Channel("TESTCH", bytes(range(32, 48)))
    pkt2 = decode_envelope(env, [wrong])
    check("wrong key does not decode",
          pkt2 is not None and pkt2.data is None)
    # MQTT codec shapes (mqtt_wire.hpp / mqtt.cpp forms).
    conn = mqtt_connect_packet("cid", "user", "pass", 60)
    check("MQTT CONNECT shape",
          conn[0] == 0x10 and b"MQTT" in conn and b"cid" in conn)
    sub = mqtt_subscribe_packet(7, ["msh/JP/2/e/TESTCH/+"])
    check("MQTT SUBSCRIBE shape", sub[0] == 0x82 and sub[-1] == 0)
    pub = mqtt_publish_packet("msh/JP/2/e/TESTCH/!11111111", env)
    check("MQTT PUBLISH shape", pub[0] == 0x30 and env in pub)
    failed = [n for n, ok in checks if not ok]
    print(f"selftest: {len(checks) - len(failed)}/{len(checks)} passed")
    return 1 if failed else 0


# ------------------------------------------------------------------ main
def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="YN_R virtual-node MQTT client for JPEQ Lite DM")
    parser.add_argument("--config", help="own JSON config path")
    parser.add_argument("--from-meshchat-cfg",
                        help="import broker/node/channels from a "
                             "MeshtastiQuest meshchat.cfg")
    parser.add_argument("--from-send-config-h",
                        help="import broker/channel from a Lite "
                             "send_config.h")
    parser.add_argument("--to", help="JPEQ Lite node id (!xxxxxxxx)")
    parser.add_argument("--channel",
                        help="channel name to send on (default: "
                             "config send_channel)")
    parser.add_argument("--send", metavar="TEXT",
                        help="DM text to JPEQ Lite, e.g. '#EQ'")
    parser.add_argument("--msg", metavar="TEXT",
                        help="maintenance relay: DM '#msg <TEXT>' "
                             "(sender must be allowlisted on Lite)")
    parser.add_argument("--announce", action="store_true",
                        help="broadcast YN_R NodeInfo before sending")
    parser.add_argument("--nodeinfo-request", action="store_true",
                        help="directed NodeInfo request to JPEQ Lite")
    parser.add_argument("--want-ack", action="store_true",
                        help="set want_ack on the DM (default off, "
                             "MeshtastiQuest/Python MQTT form)")
    parser.add_argument("--listen", action="store_true",
                        help="listen only (no send)")
    parser.add_argument("--all", action="store_true",
                        help="print every decryptable packet, not "
                             "only DMs to YN_R / broadcasts")
    parser.add_argument("--wait", type=float, default=180.0,
                        help="seconds to listen after sending "
                             "(default 180; 0 = do not wait)")
    parser.add_argument("--dry-run", action="store_true",
                        help="build the envelope(s) and print topic/"
                             "sizes only; no network, no real send")
    parser.add_argument("--selftest", action="store_true",
                        help="offline unit checks, then exit")
    args = parser.parse_args(argv)

    if args.selftest:
        return selftest()

    try:
        cfg = load_config(args)
        validate_config(cfg, need_broker=not args.dry_run)
        channel = cfg.channel_by_name(cfg.send_channel)
    except (ConfigError, OSError, ValueError) as exc:
        print(f"config error: {exc}", file=sys.stderr)
        return 2

    texts: list[tuple[str, int, bytes]] = []  # (label, to, data)
    if args.announce:
        texts.append(("nodeinfo-announce", BROADCAST, build_data_nodeinfo(
            node_id_string(cfg.node_id), cfg.long_name, cfg.short_name)))
    if args.nodeinfo_request:
        texts.append(("nodeinfo-request", cfg.lite_node,
                      build_data_nodeinfo(
                          node_id_string(cfg.node_id), cfg.long_name,
                          cfg.short_name, want_response=True,
                          dest=cfg.lite_node, source=cfg.node_id)))
    dm_text = None
    if args.msg is not None:
        dm_text = "#msg " + args.msg
    elif args.send is not None:
        dm_text = args.send
    if dm_text is not None:
        texts.append(("dm", cfg.lite_node, build_data_text(dm_text)))

    if not texts and not args.listen:
        parser.error("nothing to do: give --send/--msg/--announce/"
                     "--nodeinfo-request or --listen")

    ids = PacketIdSource(default_state_path(cfg))
    topic = cfg.topic(channel.name, cfg.node_id)

    if args.dry_run:
        for label, to_node, data in texts:
            pid = ids.take()
            try:
                env = build_envelope(channel, cfg.node_id, to_node, pid,
                                     data, cfg.hop_limit,
                                     want_ack=args.want_ack
                                     and label == "dm")
            except ConfigError as exc:
                print(f"error: {exc}", file=sys.stderr)
                return 2
            print(f"dry-run {label}: topic={topic} "
                  f"from={node_id_string(cfg.node_id)} "
                  f"to={node_id_string(to_node)} "
                  f"channel={channel.name} hash=0x{channel.hash:02x} "
                  f"packet_id={pid:08x} envelope={len(env)}B "
                  f"(not sent)")
        print(f"subscribe topics would be: {cfg.subscribe_topics()}")
        return 0

    client_id = (f"yn-r-mqtt-{cfg.node_id:08x}-"
                 f"{secrets.token_hex(3)}")
    client = MqttClient(cfg.host, cfg.port, cfg.tls, cfg.username,
                        cfg.password, client_id, cfg.keepalive_sec)
    seen: set[tuple[int, int]] = set()
    try:
        client.connect()
        topics = cfg.subscribe_topics()
        client.subscribe(topics)
        print(f"connected {cfg.host}:{cfg.port} as "
              f"{node_id_string(cfg.node_id)} ({cfg.long_name}); "
              f"subscribed {topics}", flush=True)
        for label, to_node, data in texts:
            pid = ids.take()
            env = build_envelope(channel, cfg.node_id, to_node, pid,
                                 data, cfg.hop_limit,
                                 want_ack=args.want_ack
                                 and label == "dm")
            client.publish(topic, env)
            seen.add((cfg.node_id, pid))
            print(f"sent {label} topic={topic} "
                  f"to={node_id_string(to_node)} "
                  f"packet_id={pid:08x} envelope={len(env)}B",
                  flush=True)
        wait = args.wait
        if wait > 0:
            print(f"listening {wait:g}s for replies "
                  f"(Ctrl-C to stop)...", flush=True)
            deadline = time.monotonic() + wait
            while time.monotonic() < deadline:
                got = client.poll(min(5.0, deadline - time.monotonic()))
                if got is None:
                    continue
                rx_topic, payload = got
                pkt = decode_envelope(payload, cfg.channels)
                if pkt is None:
                    if args.all:
                        print(f"[{rx_topic}] unparseable envelope "
                              f"{len(payload)}B", flush=True)
                    continue
                key = (pkt.from_node, pkt.packet_id)
                if key in seen:
                    continue
                seen.add(key)
                if not args.all and pkt.from_node == cfg.node_id:
                    continue  # own echo from the broker
                if not args.all and pkt.to_node not in (
                        cfg.node_id, BROADCAST):
                    continue
                line = describe_packet(pkt, cfg.node_id)
                if line:
                    print(line, flush=True)
    except KeyboardInterrupt:
        print("stopped")
    except (MqttError, OSError, ConfigError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
    finally:
        client.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())

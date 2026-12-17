#pragma once
// mesh_packet.hpp -- Meshtastic-compatible packet construction (portable
// C++17, no Arduino).  Used identically for the LoRa air packet and for
// the MQTT ServiceEnvelope copy, so both routes carry the same
// (from, packet_id) and the same ciphertext; a receiver that hears
// both shows the message once.
//
// Sources (workspace, proven on air by the existing receiver):
//   ~/workspace/spresense-dc-report/meshtastic-wire-spec.md
//     JP region 920.5-923.5 MHz, LongFast SF11/BW250/CR4-5, sync word
//     0x2B, preamble 16, CRC on, frequency from the PRIMARY channel
//     name hash (empty primary name = "LongFast" -> slot 11 ->
//     923.375 MHz), channel hash = xor(name) ^ xor(expanded PSK),
//     16-byte little-endian header, Data protobuf with field 9
//     bitfield OK_TO_MQTT, AES-CTR nonce = packetId(u64 LE) ||
//     from(u32 LE) || 0, counter in the last 4 bytes.
//   DcReportManagerTx.ino (receiver, on air): same construction,
//     node number = low 32 bits of the ESP32 eFuse MAC, MQTT
//     ServiceEnvelope field numbers (packet=1, channel_id=2,
//     gateway_id=3; MeshPacket from=1 fixed32, to=2 fixed32,
//     channel=3, encrypted=5, id=6 fixed32, hop_limit=9,
//     hop_start=15).
//   Python JPEQ (jpeq_tx_yakitama_40.py, MeshtasticMqtt.send_text):
//     _expand_psk / _aes_ctr semantics mirrored below; MeshPacket
//     want_ack=false (proto3 default, not serialised), hop_limit=1,
//     hop_start=1, via_mqtt=true (prepared 2026-12-14, not deployed).  via_mqtt is field 14 in
//     mesh.proto; if that number were wrong the field would be an
//     unknown varint and ignored by protobuf parsers, so the risk is
//     cosmetic.  One deliberate difference from the Python MQTT copy:
//     Python builds its MQTT Data without the bitfield, while the
//     LoRa copy built by its node carries it.  Here both copies are
//     the identical bytes (bitfield included), which is what a
//     genuine Meshtastic gateway uplink contains.
//
// The channel key itself is configuration filled in by YNGMT on the
// device/PC side only.  Nothing in this file contains a real key.

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace jpeq_send {

// ---------------------------------------------------------------- AES
// Encrypt-only AES-128/256.  The S-box is computed at first use
// (GF(2^8) inverse + affine transform, as in the receiver sketch) so
// there is no 256-entry table to mistype.  Host tests check the
// FIPS-197 vectors and the NIST SP 800-38A CTR vector, and the full
// Meshtastic packet vector against OpenSSL.
class AesEncrypt {
 public:
  // key_len 16 or 32.  Returns false otherwise.
  bool set_key(const uint8_t* key, size_t key_len) {
    if (key_len != 16 && key_len != 32) return false;
    ensure_sbox();
    nk_ = static_cast<int>(key_len / 4);
    nr_ = nk_ + 6;
    std::memcpy(round_keys_, key, key_len);
    uint8_t rcon = 1;
    for (int i = nk_; i < 4 * (nr_ + 1); ++i) {
      uint8_t t[4];
      std::memcpy(t, round_keys_ + 4 * (i - 1), 4);
      if (i % nk_ == 0) {
        uint8_t tmp = t[0];
        t[0] = static_cast<uint8_t>(sbox_[t[1]] ^ rcon);
        t[1] = sbox_[t[2]];
        t[2] = sbox_[t[3]];
        t[3] = sbox_[tmp];
        rcon = xtime(rcon);
      } else if (nk_ > 6 && i % nk_ == 4) {
        for (int j = 0; j < 4; ++j) t[j] = sbox_[t[j]];
      }
      for (int j = 0; j < 4; ++j)
        round_keys_[4 * i + j] =
            static_cast<uint8_t>(round_keys_[4 * (i - nk_) + j] ^ t[j]);
    }
    ready_ = true;
    return true;
  }

  bool ready() const { return ready_; }

  void encrypt_block(const uint8_t in[16], uint8_t out[16]) const {
    uint8_t s[16];
    for (int i = 0; i < 16; ++i)
      s[i] = static_cast<uint8_t>(in[i] ^ round_keys_[i]);
    for (int round = 1; round < nr_; ++round) {
      sub_shift(s);
      mix_columns(s);
      for (int i = 0; i < 16; ++i)
        s[i] = static_cast<uint8_t>(s[i] ^ round_keys_[16 * round + i]);
    }
    sub_shift(s);
    for (int i = 0; i < 16; ++i)
      out[i] = static_cast<uint8_t>(s[i] ^ round_keys_[16 * nr_ + i]);
  }

  // AES-CTR with the Meshtastic counter layout: the nonce is the
  // initial counter block; only its last 4 bytes (big-endian) count
  // up (CryptoEngine setCounterSize(4)).  For our payload sizes the
  // last 4 bytes start at zero and never overflow, so this equals
  // full-128-bit CTR (what the Python _aes_ctr does) byte for byte.
  void ctr_crypt(const uint8_t nonce[16], const uint8_t* in, uint8_t* out,
                 size_t len) const {
    uint8_t counter[16];
    std::memcpy(counter, nonce, 16);
    size_t done = 0;
    while (done < len) {
      uint8_t stream[16];
      encrypt_block(counter, stream);
      size_t take = len - done < 16 ? len - done : 16;
      for (size_t i = 0; i < take; ++i)
        out[done + i] = static_cast<uint8_t>(in[done + i] ^ stream[i]);
      done += take;
      uint32_t tail = (static_cast<uint32_t>(counter[12]) << 24) |
                      (static_cast<uint32_t>(counter[13]) << 16) |
                      (static_cast<uint32_t>(counter[14]) << 8) |
                      static_cast<uint32_t>(counter[15]);
      ++tail;
      counter[12] = static_cast<uint8_t>(tail >> 24);
      counter[13] = static_cast<uint8_t>(tail >> 16);
      counter[14] = static_cast<uint8_t>(tail >> 8);
      counter[15] = static_cast<uint8_t>(tail);
    }
  }

 private:
  static uint8_t xtime(uint8_t x) {
    return static_cast<uint8_t>((x << 1) ^ ((x & 0x80) ? 0x1B : 0x00));
  }
  static uint8_t gf_mul(uint8_t a, uint8_t b) {
    uint8_t r = 0;
    while (b) {
      if (b & 1) r ^= a;
      a = xtime(a);
      b = static_cast<uint8_t>(b >> 1);
    }
    return r;
  }
  void ensure_sbox() {
    if (sbox_ready_) return;
    for (int i = 0; i < 256; ++i) {
      uint8_t inv = 0;
      if (i != 0) {
        // Brute-force inverse; runs once, 255*255 worst case.
        for (int j = 1; j < 256; ++j)
          if (gf_mul(static_cast<uint8_t>(i), static_cast<uint8_t>(j)) == 1) {
            inv = static_cast<uint8_t>(j);
            break;
          }
      }
      uint8_t s = inv;
      s = static_cast<uint8_t>(s ^ ((inv << 1) | (inv >> 7)));
      s = static_cast<uint8_t>(s ^ ((inv << 2) | (inv >> 6)));
      s = static_cast<uint8_t>(s ^ ((inv << 3) | (inv >> 5)));
      s = static_cast<uint8_t>(s ^ ((inv << 4) | (inv >> 4)));
      sbox_[i] = static_cast<uint8_t>(s ^ 0x63);
    }
    sbox_ready_ = true;
  }
  void sub_shift(uint8_t s[16]) const {
    uint8_t t[16];
    // State is column-major: s[col*4+row].  SubBytes + ShiftRows.
    for (int row = 0; row < 4; ++row)
      for (int col = 0; col < 4; ++col)
        t[col * 4 + row] = sbox_[s[((col + row) % 4) * 4 + row]];
    std::memcpy(s, t, 16);
  }
  static void mix_columns(uint8_t s[16]) {
    for (int col = 0; col < 4; ++col) {
      uint8_t* a = s + col * 4;
      uint8_t t = static_cast<uint8_t>(a[0] ^ a[1] ^ a[2] ^ a[3]);
      uint8_t u = a[0];
      a[0] = static_cast<uint8_t>(a[0] ^ t ^ xtime(static_cast<uint8_t>(a[0] ^ a[1])));
      a[1] = static_cast<uint8_t>(a[1] ^ t ^ xtime(static_cast<uint8_t>(a[1] ^ a[2])));
      a[2] = static_cast<uint8_t>(a[2] ^ t ^ xtime(static_cast<uint8_t>(a[2] ^ a[3])));
      a[3] = static_cast<uint8_t>(a[3] ^ t ^ xtime(static_cast<uint8_t>(a[3] ^ u)));
    }
  }

  uint8_t sbox_[256] = {};
  bool sbox_ready_ = false;
  uint8_t round_keys_[240] = {};  // AES-256: 15 round keys
  int nk_ = 0;
  int nr_ = 0;
  bool ready_ = false;
};

// ------------------------------------------------------------ PSK/key
inline const uint8_t* default_psk() {
  // Expanded form of the 1-byte PSK "AQ==" (Channels.h defaultpsk).
  static const uint8_t k[16] = {0xd4, 0xf1, 0xbb, 0x3a, 0x20, 0x29,
                                0x07, 0x59, 0xf0, 0xbc, 0xff, 0xab,
                                0xcf, 0x4e, 0x69, 0x01};
  return k;
}

inline bool base64_decode(const std::string& in, std::vector<uint8_t>& out) {
  out.clear();
  uint32_t val = 0;
  int bits = -8;
  for (char c : in) {
    if (c == '=' || c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
    int d;
    if (c >= 'A' && c <= 'Z') d = c - 'A';
    else if (c >= 'a' && c <= 'z') d = c - 'a' + 26;
    else if (c >= '0' && c <= '9') d = c - '0' + 52;
    else if (c == '+' || c == '-') d = 62;
    else if (c == '/' || c == '_') d = 63;
    else return false;
    val = ((val << 6) | static_cast<uint32_t>(d)) & 0x3FFFFFu;
    bits += 6;
    if (bits >= 0) {
      out.push_back(static_cast<uint8_t>((val >> bits) & 0xFF));
      bits -= 8;
    }
  }
  return true;
}

enum class PskResult {
  kOk,            // 16/32-byte key, or 1-byte index expanded
  kNoEncryption,  // explicit 1-byte index 0 ("AA=="): plaintext channel
  kPadded,        // other length: zero-padded/truncated to 16 (Python form)
  kEmpty,         // empty config string: outlet not configured
  kInvalid,       // not base64
};

// Mirror of Python _expand_psk / Meshtastic Channels::getKey.
inline PskResult expand_psk(const std::string& psk_b64,
                            std::vector<uint8_t>& key_out) {
  key_out.clear();
  if (psk_b64.empty()) return PskResult::kEmpty;
  std::vector<uint8_t> raw;
  if (!base64_decode(psk_b64, raw)) return PskResult::kInvalid;
  if (raw.size() <= 1) {
    if (raw.empty() || raw[0] == 0) return PskResult::kNoEncryption;
    key_out.assign(default_psk(), default_psk() + 16);
    key_out[15] = static_cast<uint8_t>(key_out[15] + raw[0] - 1);
    return PskResult::kOk;
  }
  if (raw.size() == 16 || raw.size() == 32) {
    key_out = raw;
    return PskResult::kOk;
  }
  key_out.assign(16, 0);
  std::memcpy(key_out.data(), raw.data(),
              raw.size() < 16 ? raw.size() : 16);
  return PskResult::kPadded;
}

inline uint8_t xor_hash(const uint8_t* data, size_t len) {
  uint8_t h = 0;
  for (size_t i = 0; i < len; ++i) h = static_cast<uint8_t>(h ^ data[i]);
  return h;
}

inline uint8_t channel_hash(const std::string& name,
                            const std::vector<uint8_t>& key) {
  return static_cast<uint8_t>(
      xor_hash(reinterpret_cast<const uint8_t*>(name.data()), name.size()) ^
      xor_hash(key.data(), key.size()));
}

// Frequency: JP region, LiteFast (empty primary name = preset name
// "LiteFast", 923.0 MHz); secondary channels such as JPEQLITE do
// not change the frequency.  A renamed primary keeps the LiteFast
// frequency: the preset, not the name, decides it.
inline uint32_t djb2(const std::string& s) {
  uint32_t h = 5381;
  for (unsigned char c : s) h = h * 33 + c;
  return h;
}
inline uint32_t jp_litefast_freq_hz(const std::string& primary_name) {
  (void)primary_name;
  return 923000000u;
}

// ------------------------------------------------------- protobuf bits
inline void pb_varint(std::vector<uint8_t>& out, uint64_t v) {
  do {
    uint8_t b = static_cast<uint8_t>(v & 0x7F);
    v >>= 7;
    if (v) b |= 0x80;
    out.push_back(b);
  } while (v);
}
inline void pb_bytes(std::vector<uint8_t>& out, int field,
                     const uint8_t* data, size_t len) {
  pb_varint(out, static_cast<uint64_t>(field) << 3 | 2);
  pb_varint(out, len);
  out.insert(out.end(), data, data + len);
}
inline void pb_string(std::vector<uint8_t>& out, int field,
                      const std::string& s) {
  pb_bytes(out, field, reinterpret_cast<const uint8_t*>(s.data()), s.size());
}
inline void pb_fixed32(std::vector<uint8_t>& out, int field, uint32_t v) {
  pb_varint(out, static_cast<uint64_t>(field) << 3 | 5);
  for (int i = 0; i < 4; ++i)
    out.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFF));
}
inline void pb_u32(std::vector<uint8_t>& out, int field, uint32_t v) {
  pb_varint(out, static_cast<uint64_t>(field) << 3 | 0);
  pb_varint(out, v);
}

// Data protobuf for a text message: portnum=1 (TEXT_MESSAGE_APP),
// payload=text, bitfield field 9 = 1 (OK_TO_MQTT; without it a
// gateway node displays the packet but does not uplink it).
inline std::vector<uint8_t> build_data_text(const std::string& text) {
  std::vector<uint8_t> out;
  out.reserve(text.size() + 8);
  pb_u32(out, 1, 1);
  pb_string(out, 2, text);
  pb_u32(out, 9, 1);
  return out;
}

// Last byte of a node number as carried in the header relay_node /
// next_hop bytes (firmware NodeDB::getLastByteOfNodeNum): a low byte
// of 0x00 is sent as 0xFF so it never collides with the 0 sentinels
// NO_RELAY_NODE / NO_NEXT_HOP_PREFERENCE.
inline uint8_t last_byte_of_node(uint32_t node) {
  uint8_t low = static_cast<uint8_t>(node & 0xFF);
  return low ? low : static_cast<uint8_t>(0xFF);
}

// Packet id source: random start, then counter increment (never 0,
// wraps past 0).  IDs only need per-sender uniqueness for a few
// minutes (dedup + crypto nonce); a counter guarantees no repeat
// within a boot, unlike independent random draws.
struct PacketIdCounter {
  uint32_t next_id = 0;  // 0 = not yet seeded
  uint32_t next(uint32_t random_start) {
    if (next_id == 0) {
      next_id = random_start ? random_start : 1;
    }
    uint32_t id = next_id;
    next_id = id + 1;
    if (next_id == 0) next_id = 1;
    return id;
  }
};

// Data protobuf for NodeInfo: portnum=4 (NODEINFO_APP), payload=User
// {id=1, long_name=2, short_name=3, hw_model=5, role=7,
// is_unmessagable=9}, bitfield=1.  role CLIENT=0 and
// is_unmessagable=false are encoded explicitly (official firmware
// sets both; is_unmessagable is an optional field whose presence
// apps use to decide the node can be messaged).
inline std::vector<uint8_t> build_data_nodeinfo(const std::string& node_id,
                                                const std::string& long_name,
                                                const std::string& short_name,
                                                uint32_t hw_model) {
  std::vector<uint8_t> user;
  pb_string(user, 1, node_id);
  pb_string(user, 2, long_name);
  pb_string(user, 3, short_name);
  pb_u32(user, 5, hw_model);
  pb_u32(user, 7, 0);  // role = CLIENT (explicit)
  pb_u32(user, 9, 0);  // is_unmessagable = false (explicit)
  std::vector<uint8_t> out;
  pb_u32(out, 1, 4);
  pb_bytes(out, 2, user.data(), user.size());
  pb_u32(out, 9, 1);
  return out;
}

struct MeshConfig {
  uint32_t from_node = 0;
  std::string channel_name = "JPEQLITE";
  std::vector<uint8_t> key;  // empty = plaintext channel (explicit AA==)
  uint8_t hash = 0;
  // Prepared 2026-12-14 (not deployed): hop_limit=1/hop_start=1
  // for both routes (air flags and MQTT envelope), matching the
  // decided Python JPEQ change.  Was 3/3.
  int hop_limit = 1;
};

// Build the on-air packet: 16-byte header || encrypted Data.
// to_node = 0xFFFFFFFF for broadcast.  want_ack only for DM (Python
// v3.9 plain-DM path).  Returns empty on oversize (>255 total).
inline std::vector<uint8_t> build_air_packet(const MeshConfig& cfg,
                                             AesEncrypt& aes, uint32_t to_node,
                                             uint32_t packet_id,
                                             bool want_ack,
                                             const std::vector<uint8_t>& data) {
  if (16 + data.size() > 255) return {};
  std::vector<uint8_t> out;
  out.reserve(16 + data.size());
  auto put32 = [&out](uint32_t v) {
    for (int i = 0; i < 4; ++i)
      out.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFF));
  };
  put32(to_node);
  put32(cfg.from_node);
  put32(packet_id);
  uint8_t flags = static_cast<uint8_t>(
      (cfg.hop_limit & 0x07) | ((cfg.hop_limit & 0x07) << 5) |
      (want_ack ? 0x08 : 0x00));
  out.push_back(flags);
  out.push_back(cfg.hash);
  out.push_back(0);  // next_hop
  out.push_back(last_byte_of_node(cfg.from_node));  // relay_node = us
  size_t cipher_at = out.size();
  out.insert(out.end(), data.begin(), data.end());
  if (!cfg.key.empty()) {
    uint8_t nonce[16] = {};
    for (int i = 0; i < 4; ++i) {
      nonce[i] = static_cast<uint8_t>((packet_id >> (8 * i)) & 0xFF);
      nonce[8 + i] = static_cast<uint8_t>((cfg.from_node >> (8 * i)) & 0xFF);
    }
    aes.ctr_crypt(nonce, data.data(), out.data() + cipher_at, data.size());
  }
  return out;
}

// MQTT ServiceEnvelope wrapping the same encrypted Data bytes.
// gateway_id is "!xxxxxxxx" (lowercase hex, receiver/Python form).
inline std::vector<uint8_t> build_envelope(const MeshConfig& cfg,
                                           uint32_t to_node,
                                           uint32_t packet_id,
                                           const uint8_t* cipher,
                                           size_t cipher_len,
                                           const std::string& gateway_id) {
  std::vector<uint8_t> mp;
  pb_fixed32(mp, 1, cfg.from_node);
  pb_fixed32(mp, 2, to_node);
  pb_u32(mp, 3, cfg.hash);
  pb_bytes(mp, 5, cipher, cipher_len);
  pb_fixed32(mp, 6, packet_id);
  pb_u32(mp, 9, static_cast<uint32_t>(cfg.hop_limit));
  pb_u32(mp, 14, 1);  // via_mqtt (Python sets it; see header note)
  pb_u32(mp, 15, static_cast<uint32_t>(cfg.hop_limit));  // hop_start
  std::vector<uint8_t> out;
  pb_bytes(out, 1, mp.data(), mp.size());
  pb_string(out, 2, cfg.channel_name);
  pb_string(out, 3, gateway_id);
  return out;
}

// PKI DM MQTT copy: channel_id "PKI", MeshPacket channel 0,
// pki_encrypted (field 17) true, public_key (field 16) = sender
// public key, same packet_id/ciphertext as the LoRa packet.
inline std::vector<uint8_t> build_pki_envelope(
    uint32_t from_node, uint32_t to_node, uint32_t packet_id,
    bool want_ack, int hop_limit, const uint8_t* cipher,
    size_t cipher_len, const uint8_t* sender_public_key,
    const std::string& gateway_id) {
  std::vector<uint8_t> mp;
  pb_fixed32(mp, 1, from_node);
  pb_fixed32(mp, 2, to_node);
  pb_u32(mp, 3, 0);  // channel 0 = PKI
  pb_bytes(mp, 5, cipher, cipher_len);
  pb_fixed32(mp, 6, packet_id);
  pb_u32(mp, 9, static_cast<uint32_t>(hop_limit));
  if (want_ack) pb_u32(mp, 10, 1);
  pb_u32(mp, 14, 1);  // via_mqtt
  pb_u32(mp, 15, static_cast<uint32_t>(hop_limit));  // hop_start
  if (sender_public_key) pb_bytes(mp, 16, sender_public_key, 32);
  pb_u32(mp, 17, 1);  // pki_encrypted
  std::vector<uint8_t> out;
  pb_bytes(out, 1, mp.data(), mp.size());
  pb_string(out, 2, "PKI");
  pb_string(out, 3, gateway_id);
  return out;
}

// Relay MQTT uplink: wrap a relayed air packet as a gateway
// envelope, preserving from/to/id/ciphertext.  Caller decides the
// channel_id from the air channel hash (unknown hash = no uplink).
inline std::vector<uint8_t> build_relay_envelope(
    const uint8_t* packet, size_t packet_len,
    const std::string& channel_id, const std::string& gateway_id) {
  if (packet_len < 16) return {};
  auto rd32 = [packet](size_t at) {
    return static_cast<uint32_t>(packet[at]) |
           (static_cast<uint32_t>(packet[at + 1]) << 8) |
           (static_cast<uint32_t>(packet[at + 2]) << 16) |
           (static_cast<uint32_t>(packet[at + 3]) << 24);
  };
  uint32_t to_node = rd32(0), from_node = rd32(4), packet_id = rd32(8);
  uint8_t flags = packet[12], hash = packet[13];
  std::vector<uint8_t> mp;
  pb_fixed32(mp, 1, from_node);
  pb_fixed32(mp, 2, to_node);
  pb_u32(mp, 3, hash);
  pb_bytes(mp, 5, packet + 16, packet_len - 16);
  pb_fixed32(mp, 6, packet_id);
  pb_u32(mp, 9, flags & 0x07);              // hop_limit (relayed)
  if (flags & 0x08) pb_u32(mp, 10, 1);      // want_ack
  pb_u32(mp, 14, 1);                        // via_mqtt
  pb_u32(mp, 15, (flags >> 5) & 0x07);      // hop_start
  if (hash == 0) pb_u32(mp, 17, 1);         // pki_encrypted
  if (packet[14]) pb_u32(mp, 18, packet[14]);  // next_hop
  if (packet[15]) pb_u32(mp, 19, packet[15]);  // relay_node
  std::vector<uint8_t> out;
  pb_bytes(out, 1, mp.data(), mp.size());
  pb_string(out, 2, channel_id);
  pb_string(out, 3, gateway_id);
  return out;
}

inline std::string node_id_string(uint32_t node) {
  char buf[16];
  std::snprintf(buf, sizeof(buf), "!%08x", node);
  return buf;
}

// Parse a DM target "!xxxxxxxx" (hex, with or without '!').
// Returns 0 on failure (0 is not a usable destination here).
inline uint32_t parse_node_id(const std::string& s) {
  const char* p = s.c_str();
  if (*p == '!') ++p;
  if (!*p) return 0;
  uint32_t v = 0;
  int digits = 0;
  for (; *p; ++p) {
    int d;
    if (*p >= '0' && *p <= '9') d = *p - '0';
    else if (*p >= 'a' && *p <= 'f') d = *p - 'a' + 10;
    else if (*p >= 'A' && *p <= 'F') d = *p - 'A' + 10;
    else return 0;
    v = (v << 4) | static_cast<uint32_t>(d);
    if (++digits > 8) return 0;
  }
  return v;
}

}  // namespace jpeq_send

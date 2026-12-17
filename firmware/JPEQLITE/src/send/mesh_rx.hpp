#pragma once
// mesh_rx.hpp -- Meshtastic packet reception parsing (portable C++17).
//
// Air packet: 16-byte header (to, from, id LE32; flags; channel
// hash; next_hop; relay) || payload.  Channel packets carry the
// Data protobuf AES-CTR encrypted with the channel PSK (nonce =
// packetId u64 LE || from u32 LE || 0, as in mesh_packet.hpp).
// PKI DMs carry channel hash 0 and an appended sender public key +
// tag (see pki.hpp); decryption is delegated to a callback so this
// header stays crypto-implementation free and host-testable.
//
// Data protobuf fields used: 1 portnum, 2 payload, 6 request_id,
// 7 reply_id, 9 bitfield.  Portnums: TEXT_MESSAGE_APP=1,
// NODEINFO_APP=4, ROUTING_APP=5.  User protobuf: 1 id, 2 long_name,
// 3 short_name, 5 hw_model, 8 public_key (32 bytes).
// Routing protobuf: error_reason is field 3 (oneof variant;
// 0 = NONE/ACK), verified against meshtastic/protobufs mesh.proto
// and on-air bytes (18 06 = field 3, NO_CHANNEL).

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "mesh_packet.hpp"

namespace jpeq_send {

inline constexpr uint32_t kBroadcastNode = 0xFFFFFFFFu;
inline constexpr uint32_t kPortText = 1;
inline constexpr uint32_t kPortNodeInfo = 4;
inline constexpr uint32_t kPortRouting = 5;

struct RxHeader {
  uint32_t to = 0;
  uint32_t from = 0;
  uint32_t id = 0;
  uint8_t flags = 0;
  uint8_t channel_hash = 0;
  uint8_t next_hop = 0;
  uint8_t relay = 0;
  int hop_limit() const { return flags & 0x07; }
  int hop_start() const { return (flags >> 5) & 0x07; }
  bool want_ack() const { return flags & 0x08; }
  bool via_mqtt() const { return flags & 0x10; }
};

inline std::optional<RxHeader> parse_header(const uint8_t* p, size_t n) {
  if (n < 16) return std::nullopt;
  RxHeader h;
  auto rd32 = [&](size_t at) {
    return static_cast<uint32_t>(p[at]) |
           (static_cast<uint32_t>(p[at + 1]) << 8) |
           (static_cast<uint32_t>(p[at + 2]) << 16) |
           (static_cast<uint32_t>(p[at + 3]) << 24);
  };
  h.to = rd32(0);
  h.from = rd32(4);
  h.id = rd32(8);
  h.flags = p[12];
  h.channel_hash = p[13];
  h.next_hop = p[14];
  h.relay = p[15];
  return h;
}

// Minimal protobuf reader: iterates fields, exposes varint/bytes.
struct PbField {
  int number = 0;
  int wire = 0;
  uint64_t varint = 0;
  const uint8_t* bytes = nullptr;
  size_t bytes_len = 0;
};
inline bool pb_next(const uint8_t*& p, const uint8_t* end, PbField& f) {
  auto read_varint = [&](uint64_t& v) {
    v = 0;
    int shift = 0;
    while (p < end && shift < 64) {
      uint8_t b = *p++;
      v |= static_cast<uint64_t>(b & 0x7F) << shift;
      if (!(b & 0x80)) return true;
      shift += 7;
    }
    return false;
  };
  uint64_t tag = 0;
  if (!read_varint(tag)) return false;
  f.number = static_cast<int>(tag >> 3);
  f.wire = static_cast<int>(tag & 7);
  f.bytes = nullptr;
  f.bytes_len = 0;
  switch (f.wire) {
    case 0:
      return read_varint(f.varint);
    case 2: {
      uint64_t len = 0;
      if (!read_varint(len) || len > static_cast<uint64_t>(end - p))
        return false;
      f.bytes = p;
      f.bytes_len = static_cast<size_t>(len);
      p += len;
      return true;
    }
    case 5:
      if (end - p < 4) return false;
      f.bytes = p;
      f.bytes_len = 4;
      p += 4;
      return true;
    case 1:
      if (end - p < 8) return false;
      f.bytes = p;
      f.bytes_len = 8;
      p += 8;
      return true;
    default:
      return false;
  }
}

struct RxData {
  uint32_t portnum = 0;
  std::vector<uint8_t> payload;
  bool want_response = false;  // Data field 3 (NodeInfo request)
  uint32_t request_id = 0;
  uint32_t reply_id = 0;
  bool ok_to_mqtt = false;
  uint32_t bitfield = 0;  // Data field 9 raw value
};
inline std::optional<RxData> parse_data(const uint8_t* p, size_t n) {
  RxData d;
  const uint8_t* cur = p;
  const uint8_t* end = p + n;
  bool have_port = false;
  while (cur < end) {
    PbField f;
    if (!pb_next(cur, end, f)) return std::nullopt;
    if (f.number == 1 && f.wire == 0) {
      d.portnum = static_cast<uint32_t>(f.varint);
      have_port = true;
    } else if (f.number == 2 && f.wire == 2) {
      d.payload.assign(f.bytes, f.bytes + f.bytes_len);
    } else if (f.number == 3 && f.wire == 0) {
      d.want_response = f.varint != 0;
    } else if (f.number == 6 && f.wire == 5 && f.bytes_len == 4) {
      d.request_id = static_cast<uint32_t>(f.bytes[0]) |
                     (static_cast<uint32_t>(f.bytes[1]) << 8) |
                     (static_cast<uint32_t>(f.bytes[2]) << 16) |
                     (static_cast<uint32_t>(f.bytes[3]) << 24);
    } else if (f.number == 6 && f.wire == 0) {
      d.request_id = static_cast<uint32_t>(f.varint);
    } else if (f.number == 7 && f.wire == 5 && f.bytes_len == 4) {
      d.reply_id = static_cast<uint32_t>(f.bytes[0]) |
                   (static_cast<uint32_t>(f.bytes[1]) << 8) |
                   (static_cast<uint32_t>(f.bytes[2]) << 16) |
                   (static_cast<uint32_t>(f.bytes[3]) << 24);
    } else if (f.number == 9 && f.wire == 0) {
      d.bitfield = static_cast<uint32_t>(f.varint);
      d.ok_to_mqtt = (f.varint & 1) != 0;
    }
  }
  if (!have_port) return std::nullopt;
  return d;
}

struct RxNodeInfo {
  std::string id;
  std::string long_name;
  std::string short_name;
  uint32_t hw_model = 0;
  uint32_t role = 0;                 // User field 7 (CLIENT=0)
  bool has_is_unmessagable = false;  // User field 9 presence
  bool is_unmessagable = false;
  std::vector<uint8_t> public_key;  // 32 bytes when present
};
inline std::optional<RxNodeInfo> parse_nodeinfo(const uint8_t* p, size_t n) {
  RxNodeInfo info;
  const uint8_t* cur = p;
  const uint8_t* end = p + n;
  while (cur < end) {
    PbField f;
    if (!pb_next(cur, end, f)) return std::nullopt;
    if (f.wire == 2 && f.number == 1)
      info.id.assign(reinterpret_cast<const char*>(f.bytes), f.bytes_len);
    else if (f.wire == 2 && f.number == 2)
      info.long_name.assign(reinterpret_cast<const char*>(f.bytes),
                            f.bytes_len);
    else if (f.wire == 2 && f.number == 3)
      info.short_name.assign(reinterpret_cast<const char*>(f.bytes),
                             f.bytes_len);
    else if (f.wire == 0 && f.number == 5)
      info.hw_model = static_cast<uint32_t>(f.varint);
    else if (f.wire == 0 && f.number == 7)
      info.role = static_cast<uint32_t>(f.varint);
    else if (f.wire == 0 && f.number == 9) {
      info.has_is_unmessagable = true;
      info.is_unmessagable = f.varint != 0;
    }
    else if (f.wire == 2 && f.number == 8)
      info.public_key.assign(f.bytes, f.bytes + f.bytes_len);
  }
  return info;
}

// Routing payload: error_reason is field 3 varint (0 = NONE = ACK).
// Field 1 is the route_request oneof variant (length-delimited), so
// a varint field 1 can only be an old Lite build; accept it as a
// fallback, but field 3 wins when both are present.
inline std::optional<uint32_t> parse_routing_error(const uint8_t* p,
                                                   size_t n) {
  const uint8_t* cur = p;
  const uint8_t* end = p + n;
  std::optional<uint32_t> legacy;
  while (cur < end) {
    PbField f;
    if (!pb_next(cur, end, f)) return std::nullopt;
    if (f.number == 3 && f.wire == 0)
      return static_cast<uint32_t>(f.varint);
    if (f.number == 1 && f.wire == 0)
      legacy = static_cast<uint32_t>(f.varint);
  }
  if (legacy) return legacy;
  return 0;  // empty Routing = error_reason NONE (proto3 default)
}

enum class RxKind {
  kChannel,    // decrypted with channel PSK (or plaintext channel)
  kPki,        // decrypted via PKI callback
  // Hash 0 addressed to us but PKI decryption failed: sender key
  // unknown (first contact) or stale.  The caller answers with a
  // PKI_UNKNOWN_PUBKEY NAK so the sender transmits its NodeInfo
  // (dm_rx_policy.hpp); dropping this silently deadlocks DM.
  kPkiUndecryptable,
  // Channel hash we do not hold (e.g. the peer's primary channel).
  // Only actionable when addressed to us (NO_CHANNEL NAK).
  kOtherChannel,
  kNotForUs,   // DM to another node on a hash we cannot read
  kMalformed,
};
struct RxPacket {
  RxKind kind = RxKind::kMalformed;
  RxHeader header;
  RxData data;
  std::vector<uint8_t> sender_public_key;  // PKI-carried key, if any
  bool is_dm_to_us = false;
  // Index into the caller's channel list that decrypted this
  // packet; -1 for PKI / undecryptable / malformed.
  int channel_index = -1;
};

// One channel we can decrypt: its on-air hash and key (aes null or
// not ready = plaintext channel).  Lite holds two: its own
// JPEQLITE channel and the primary LongFast channel.  The primary
// entry is not optional decoration: stock firmware never
// PKI-encrypts Routing packets, so the ACK for a PKI DM reply
// comes back channel-encrypted on the peer's primary channel
// (LongFast/AQ==, hash 0x08).  Decoding only the JPEQLITE hash
// dropped every such ACK (with the old EQ== key the hash even
// matched 0x08 and decryption produced garbage), the pending-ACK
// entry never cleared, and the 240 s timeout resent each reply
// line once -- the duplicated #EQ reply of 2026-12-14.  Primary
// NodeInfo broadcasts are learned through the same entry.
struct RxChannel {
  uint8_t hash = 0;
  AesEncrypt* aes = nullptr;
};

// PKI decrypt callback: given header + payload bytes after header,
// returns plaintext Data bytes and fills sender key; nullopt on
// failure.  Implemented in pki.hpp (device) / test doubles (host).
using PkiDecryptFn = std::function<std::optional<std::vector<uint8_t>>(
    const RxHeader&, const uint8_t*, size_t, std::vector<uint8_t>&)>;

inline RxPacket decode_rx_packet(const uint8_t* p, size_t n,
                                 uint32_t our_node,
                                 const RxChannel* channels,
                                 size_t channel_count,
                                 const PkiDecryptFn& pki_decrypt) {
  RxPacket out;
  auto header = parse_header(p, n);
  if (!header) return out;
  out.header = *header;
  out.is_dm_to_us = header->to == our_node;
  const uint8_t* payload = p + 16;
  size_t payload_len = n - 16;
  if (header->channel_hash == 0 && out.is_dm_to_us && pki_decrypt) {
    auto dec = pki_decrypt(*header, payload, payload_len,
                           out.sender_public_key);
    if (!dec) {
      out.kind = RxKind::kPkiUndecryptable;
      return out;
    }
    auto data = parse_data(dec->data(), dec->size());
    if (!data) {
      out.kind = RxKind::kMalformed;
      return out;
    }
    out.kind = RxKind::kPki;
    out.data = *data;
    return out;
  }
  // Try every held channel whose hash matches, in caller order.
  // Hashes are one byte and collide (JPEQLITE+EQ== and
  // LongFast+AQ== were both 0x08), so a hash match is only a
  // candidate: the decryption that yields a Data protobuf with a
  // portnum we act on wins; a merely parseable result is kept as
  // fallback so single-channel behaviour is unchanged.
  bool any_match = false;
  std::optional<RxData> fallback;
  int fallback_index = -1;
  for (size_t i = 0; i < channel_count; ++i) {
    if (channels[i].hash != header->channel_hash) continue;
    any_match = true;
    std::vector<uint8_t> plain(payload, payload + payload_len);
    AesEncrypt* aes = channels[i].aes;
    if (aes && aes->ready()) {
      uint8_t nonce[16] = {};
      for (int b = 0; b < 4; ++b) {
        nonce[b] =
            static_cast<uint8_t>((header->id >> (8 * b)) & 0xFF);
        nonce[8 + b] =
            static_cast<uint8_t>((header->from >> (8 * b)) & 0xFF);
      }
      std::vector<uint8_t> dec(payload_len);
      aes->ctr_crypt(nonce, payload, dec.data(), payload_len);
      plain = dec;
    }
    auto data = parse_data(plain.data(), plain.size());
    if (!data) continue;
    if (data->portnum == kPortText || data->portnum == kPortNodeInfo ||
        data->portnum == kPortRouting) {
      out.kind = RxKind::kChannel;
      out.data = *data;
      out.channel_index = static_cast<int>(i);
      return out;
    }
    if (!fallback) {
      fallback = data;
      fallback_index = static_cast<int>(i);
    }
  }
  if (fallback) {
    out.kind = RxKind::kChannel;
    out.data = *fallback;
    out.channel_index = fallback_index;
    return out;
  }
  if (any_match) {
    out.kind = RxKind::kMalformed;
    return out;
  }
  out.kind = (header->channel_hash == 0 && !out.is_dm_to_us)
                 ? RxKind::kNotForUs
                 : RxKind::kOtherChannel;
  return out;
}

// Single-channel form (host tests and any caller holding one
// channel); the sketch passes JPEQLITE + primary, above.
inline RxPacket decode_rx_packet(const uint8_t* p, size_t n,
                                 uint32_t our_node,
                                 uint8_t our_channel_hash,
                                 AesEncrypt* channel_aes,
                                 const PkiDecryptFn& pki_decrypt) {
  const RxChannel channel{our_channel_hash, channel_aes};
  return decode_rx_packet(p, n, our_node, &channel, 1, pki_decrypt);
}

// Build Data for a NodeInfo request (Python v3.6 case 1:
// sendData NODEINFO_APP wantResponse=True).  want_response is Data
// field 3 (bool).
inline std::vector<uint8_t> build_data_nodeinfo_request() {
  std::vector<uint8_t> out;
  pb_u32(out, 1, kPortNodeInfo);
  pb_u32(out, 3, 1);  // want_response
  // NodeInfo want_response packets from official firmware carry
  // bitfield 3 (OK_TO_MQTT | bit 1), not 1.
  pb_u32(out, 9, 3);
  return out;
}

// Build Data for a Routing ACK: portnum 5, payload = Routing with
// error_reason (field 3) explicitly NONE, as official firmware's
// allocAckNak encodes it (oneof variant set), request_id = acked id.
inline std::vector<uint8_t> build_data_routing_ack(uint32_t request_id) {
  std::vector<uint8_t> routing;
  pb_u32(routing, 3, 0);  // error_reason = NONE (explicit)
  std::vector<uint8_t> out;
  pb_u32(out, 1, kPortRouting);
  pb_bytes(out, 2, routing.data(), routing.size());
  pb_fixed32(out, 6, request_id);
  pb_u32(out, 9, 1);
  return out;
}

// Build Data for a Routing NAK: error_reason in the Routing
// payload (35 = PKI_UNKNOWN_PUBKEY, 6 = NO_CHANNEL; see
// dm_rx_policy.hpp), request_id = the packet being answered.
inline std::vector<uint8_t> build_data_routing_error(
    uint32_t request_id, uint32_t error_reason) {
  std::vector<uint8_t> routing;
  pb_u32(routing, 3, error_reason);  // error_reason field 3
  std::vector<uint8_t> out;
  pb_u32(out, 1, kPortRouting);
  pb_bytes(out, 2, routing.data(), routing.size());
  pb_fixed32(out, 6, request_id);
  pb_u32(out, 9, 1);
  return out;
}

// NodeInfo User payload including our public key (field 8), so
// peers can PKI-encrypt DMs to us (Python v3.6 case 2 broadcast).
inline std::vector<uint8_t> build_data_nodeinfo_with_key(
    const std::string& node_id, const std::string& long_name,
    const std::string& short_name, uint32_t hw_model,
    const uint8_t* public_key, size_t public_key_len,
    bool want_response = false) {
  std::vector<uint8_t> user;
  pb_string(user, 1, node_id);
  pb_string(user, 2, long_name);
  pb_string(user, 3, short_name);
  pb_u32(user, 5, hw_model);
  pb_u32(user, 7, 0);  // role = CLIENT (explicit; enum value 0)
  if (public_key && public_key_len > 0)
    pb_bytes(user, 8, public_key, public_key_len);
  pb_u32(user, 9, 0);  // is_unmessagable = false (explicit)
  std::vector<uint8_t> out;
  pb_u32(out, 1, kPortNodeInfo);
  pb_bytes(out, 2, user.data(), user.size());
  // want_response makes this a NodeInfo request that also carries
  // our own User+key: the peer learns our key from the request
  // itself and replies with its NodeInfo on this channel.
  if (want_response) pb_u32(out, 3, 1);
  // want_response NodeInfo carries bitfield 3 in official firmware;
  // a plain broadcast/reply carries 1 (OK_TO_MQTT).
  pb_u32(out, 9, want_response ? 3 : 1);
  return out;
}

}  // namespace jpeq_send

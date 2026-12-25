// ws_client.hpp -- minimal TLS WebSocket client for JPEQ Lite (ESP32-S3).
//
// Purpose: the two always-on EEW inputs, P2PQuake
// (wss://api.p2pquake.net/v2/ws) and Wolfx (wss://ws-api.wolfx.jp/jma_eew),
// mirroring the Python JPEQ behaviour (ping every 30 s, reconnect backoff
// 3 s doubling to 30 s -- the backoff itself is the caller's job, see
// net/include/jpeq_lite/health.h; this client only connects, polls and
// reports disconnection).
//
// Structure: the frame codec, message assembler, URL parser and the
// Sec-WebSocket-Accept computation are pure C++17 with no Arduino
// dependency and are host-tested (firmware/fetch_test.cpp).  The socket
// client proper is compiled only under ARDUINO and uses WiFiClientSecure
// from the ESP32 Arduino core 4.0.0.
//
// Certificate verification: by default the core's built-in Mozilla CA
// bundle is used (WiFiClientSecure::useBuiltinCACertBundle(), present in
// core 4.0.0; links roughly 70 KB of flash, only when called).  There is
// no silent fallback to unverified TLS: setInsecure() is reachable only
// through the explicitly named TlsVerify::kInsecureExplicit option.
// See src/fetch/README.md for the reasoning and the on-device checks
// that still have to be done.
//
// Bounds: one reassembled message is capped (default 64 KiB, matching
// the net/ parser input cap).  Oversize input is a protocol error and
// drops the connection; nothing is allocated without a cap.
#pragma once

#include <cstddef>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <functional>
#include <string>

namespace jpeq_fetch {

// ---------------------------------------------------------------- caps
inline constexpr size_t kWsDefaultMaxMessageBytes = 64 * 1024;
inline constexpr size_t kWsMaxControlPayload = 125;   // RFC 6455 sec. 5.5
inline constexpr size_t kWsMaxHeaderBytes = 14;       // 2 + 8 length + 4 mask
inline constexpr size_t kWsMaxHandshakeBytes = 4096;  // HTTP upgrade response

// ------------------------------------------------------------- opcodes
enum WsOpcode : uint8_t {
  kWsContinuation = 0x0,
  kWsText = 0x1,
  kWsBinary = 0x2,
  kWsClose = 0x8,
  kWsPing = 0x9,
  kWsPong = 0xA,
};

// Liveness: ping goes out every 30 s on both EEW sockets, so
// 60 s without any frame (pong and heartbeat included) means a
// half-open socket, not a quiet route.  Both tasks use this
// same decision (P2PQuake since the start, Wolfx from 0.2.18:
// it previously had no silence check and could report itself
// connected on a dead socket indefinitely).  last_rx_us is
// stamped at connect time, so a fresh socket never trips it;
// 0 means never connected and is not silence.
inline constexpr int64_t kWsSilenceTimeoutUs = 60LL * 1000000LL;
inline bool wsSilentTooLong(int64_t last_rx_us, int64_t now_us,
                            int64_t timeout_us =
                                kWsSilenceTimeoutUs) {
  return last_rx_us > 0 && now_us - last_rx_us > timeout_us;
}

inline bool wsIsControlOpcode(uint8_t opcode) { return opcode >= 0x8; }
inline bool wsIsKnownOpcode(uint8_t opcode) {
  return opcode == kWsContinuation || opcode == kWsText ||
         opcode == kWsBinary || opcode == kWsClose || opcode == kWsPing ||
         opcode == kWsPong;
}

// ------------------------------------------------------- frame parsing
struct WsFrameHeader {
  bool fin = false;
  uint8_t opcode = 0;
  bool masked = false;
  uint64_t payload_len = 0;
  uint8_t mask_key[4] = {0, 0, 0, 0};
  size_t header_len = 0;  // bytes consumed by the header itself
};

enum class WsParseResult { kNeedMore, kOk, kError };

// Parse one frame header from buf[0..len).  Pure; does not look at the
// payload.  Rejects (kError): RSV bits set (no extensions negotiated),
// unknown opcode, fragmented or oversize control frame, non-minimal
// length encoding, 64-bit length with the top bit set, and payload_len
// above max_payload.  Masking direction is NOT judged here: a client
// must additionally require masked == false for server frames (RFC 6455
// sec. 5.1); WsClient does, and the host test pins the behaviour.
inline WsParseResult parseWsFrameHeader(const uint8_t* buf, size_t len,
                                        uint64_t max_payload,
                                        WsFrameHeader& out) {
  if (len < 2) return WsParseResult::kNeedMore;
  const uint8_t b0 = buf[0];
  const uint8_t b1 = buf[1];
  if (b0 & 0x70) return WsParseResult::kError;  // RSV1-3
  out.fin = (b0 & 0x80) != 0;
  out.opcode = b0 & 0x0F;
  if (!wsIsKnownOpcode(out.opcode)) return WsParseResult::kError;
  out.masked = (b1 & 0x80) != 0;
  const uint8_t len7 = b1 & 0x7F;
  size_t pos = 2;
  uint64_t payload_len = 0;
  if (len7 < 126) {
    payload_len = len7;
  } else if (len7 == 126) {
    if (len < pos + 2) return WsParseResult::kNeedMore;
    payload_len = (static_cast<uint64_t>(buf[pos]) << 8) | buf[pos + 1];
    pos += 2;
    if (payload_len < 126) return WsParseResult::kError;  // non-minimal
  } else {
    if (len < pos + 8) return WsParseResult::kNeedMore;
    if (buf[pos] & 0x80) return WsParseResult::kError;  // top bit must be 0
    payload_len = 0;
    for (int i = 0; i < 8; ++i) {
      payload_len = (payload_len << 8) | buf[pos + i];
    }
    pos += 8;
    if (payload_len < 65536) return WsParseResult::kError;  // non-minimal
  }
  if (wsIsControlOpcode(out.opcode)) {
    if (!out.fin) return WsParseResult::kError;
    if (payload_len > kWsMaxControlPayload) return WsParseResult::kError;
  }
  if (payload_len > max_payload) return WsParseResult::kError;
  if (out.masked) {
    if (len < pos + 4) return WsParseResult::kNeedMore;
    std::memcpy(out.mask_key, buf + pos, 4);
    pos += 4;
  } else {
    std::memset(out.mask_key, 0, 4);
  }
  out.payload_len = payload_len;
  out.header_len = pos;
  return WsParseResult::kOk;
}

// XOR data in place with the masking key; offset is the position of
// data[0] within the frame payload (for streaming unmask).
inline void wsApplyMask(uint8_t* data, size_t len, const uint8_t key[4],
                        size_t offset = 0) {
  for (size_t i = 0; i < len; ++i) data[i] ^= key[(offset + i) & 3];
}

// ------------------------------------------------------ frame encoding
// Encode a client frame header (always masked, RFC 6455 sec. 5.3).
// Returns header size written, or 0 if out_cap is too small or the
// opcode/payload combination is invalid for a control frame.
inline size_t encodeWsFrameHeader(uint8_t opcode, bool fin,
                                  uint64_t payload_len,
                                  const uint8_t mask_key[4], uint8_t* out,
                                  size_t out_cap) {
  if (!wsIsKnownOpcode(opcode)) return 0;
  if (wsIsControlOpcode(opcode) &&
      (!fin || payload_len > kWsMaxControlPayload)) {
    return 0;
  }
  size_t need = 2 + 4;
  if (payload_len >= 126 && payload_len < 65536) need += 2;
  if (payload_len >= 65536) need += 8;
  if (out_cap < need) return 0;
  out[0] = static_cast<uint8_t>((fin ? 0x80 : 0x00) | (opcode & 0x0F));
  size_t pos = 2;
  if (payload_len < 126) {
    out[1] = static_cast<uint8_t>(0x80 | payload_len);
  } else if (payload_len < 65536) {
    out[1] = 0x80 | 126;
    out[pos++] = static_cast<uint8_t>(payload_len >> 8);
    out[pos++] = static_cast<uint8_t>(payload_len & 0xFF);
  } else {
    out[1] = 0x80 | 127;
    for (int i = 7; i >= 0; --i) {
      out[pos++] = static_cast<uint8_t>(payload_len >> (8 * i));
    }
  }
  std::memcpy(out + pos, mask_key, 4);
  pos += 4;
  return pos;
}

// Encode a whole client frame (header + masked payload) into out.
// Intended for ping/pong/close and small text sends; payload is capped
// by the caller.  Returns false without touching out on invalid input.
inline bool encodeWsFrame(uint8_t opcode, const uint8_t* payload,
                          size_t payload_len, const uint8_t mask_key[4],
                          std::string& out) {
  uint8_t header[kWsMaxHeaderBytes];
  const size_t hlen = encodeWsFrameHeader(opcode, true, payload_len,
                                          mask_key, header, sizeof(header));
  if (hlen == 0) return false;
  out.assign(reinterpret_cast<const char*>(header), hlen);
  if (payload_len > 0) {
    const size_t at = out.size();
    out.append(reinterpret_cast<const char*>(payload), payload_len);
    wsApplyMask(reinterpret_cast<uint8_t*>(&out[at]), payload_len, mask_key);
  }
  return true;
}

// ------------------------------------------------- message reassembly
// Reassembles fragmented data messages.  Control frames are handled by
// the caller and must not be fed here (they may legally arrive between
// fragments).  Total size is capped; exceeding the cap is an error and
// resets the assembler.
class WsMessageAssembler {
 public:
  enum class Result { kIncomplete, kComplete, kError };

  explicit WsMessageAssembler(size_t max_message_bytes =
                                  kWsDefaultMaxMessageBytes)
      : max_(max_message_bytes) {}

  void reset() {
    data_.clear();
    in_progress_ = false;
    is_text_ = false;
  }

  bool inProgress() const { return in_progress_; }
  bool isText() const { return is_text_; }
  const std::string& data() const { return data_; }
  size_t maxMessageBytes() const { return max_; }

  Result feed(bool fin, uint8_t opcode, const uint8_t* payload,
              size_t payload_len) {
    if (opcode == kWsText || opcode == kWsBinary) {
      if (in_progress_) {  // new message while fragmented one is open
        reset();
        return Result::kError;
      }
      is_text_ = (opcode == kWsText);
      data_.clear();
    } else if (opcode == kWsContinuation) {
      if (!in_progress_) {
        reset();
        return Result::kError;
      }
    } else {
      reset();
      return Result::kError;  // control frames do not belong here
    }
    if (payload_len > max_ || data_.size() > max_ - payload_len) {
      reset();
      return Result::kError;  // over cap: drop whole message
    }
    if (payload_len > 0) {
      data_.append(reinterpret_cast<const char*>(payload), payload_len);
    }
    if (!fin) {
      in_progress_ = true;
      return Result::kIncomplete;
    }
    in_progress_ = false;
    return Result::kComplete;
  }

 private:
  size_t max_;
  std::string data_;
  bool in_progress_ = false;
  bool is_text_ = false;
};

// ------------------------------------------------------------ URL parse
struct WsUrlParts {
  bool tls = true;
  std::string host;
  uint16_t port = 443;
  std::string path = "/";  // path + query, always starts with '/'
};

// Parse ws:// or wss:// URLs.  No userinfo, no fragment (fragment is
// stripped if present).  Pure; host-tested.
inline bool parseWsUrl(const char* url, WsUrlParts& out) {
  if (url == nullptr) return false;
  const std::string u(url);
  size_t pos = 0;
  if (u.compare(0, 6, "wss://") == 0) {
    out.tls = true;
    out.port = 443;
    pos = 6;
  } else if (u.compare(0, 5, "ws://") == 0) {
    out.tls = false;
    out.port = 80;
    pos = 5;
  } else {
    return false;
  }
  const size_t slash = u.find('/', pos);
  const std::string authority =
      u.substr(pos, slash == std::string::npos ? std::string::npos
                                               : slash - pos);
  if (authority.empty() || authority.find('@') != std::string::npos) {
    return false;
  }
  const size_t colon = authority.rfind(':');
  if (colon != std::string::npos) {
    if (colon == 0 || colon + 1 >= authority.size()) return false;
    long port = 0;
    for (size_t i = colon + 1; i < authority.size(); ++i) {
      if (authority[i] < '0' || authority[i] > '9') return false;
      port = port * 10 + (authority[i] - '0');
      if (port > 65535) return false;
    }
    if (port == 0) return false;
    out.port = static_cast<uint16_t>(port);
    out.host = authority.substr(0, colon);
  } else {
    out.host = authority;
  }
  if (out.host.empty()) return false;
  out.path = (slash == std::string::npos) ? "/" : u.substr(slash);
  const size_t hash = out.path.find('#');
  if (hash != std::string::npos) out.path.resize(hash);
  if (out.path.empty()) out.path = "/";
  return true;
}

// ------------------------------------------- handshake helpers (pure)
// Base64 (standard alphabet, with padding).  Used for
// Sec-WebSocket-Key / -Accept.
inline std::string wsBase64Encode(const uint8_t* data, size_t len) {
  static const char kAlphabet[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((len + 2) / 3) * 4);
  for (size_t i = 0; i < len; i += 3) {
    const uint32_t b0 = data[i];
    const uint32_t b1 = (i + 1 < len) ? data[i + 1] : 0;
    const uint32_t b2 = (i + 2 < len) ? data[i + 2] : 0;
    const uint32_t v = (b0 << 16) | (b1 << 8) | b2;
    out.push_back(kAlphabet[(v >> 18) & 63]);
    out.push_back(kAlphabet[(v >> 12) & 63]);
    out.push_back(i + 1 < len ? kAlphabet[(v >> 6) & 63] : '=');
    out.push_back(i + 2 < len ? kAlphabet[v & 63] : '=');
  }
  return out;
}

namespace ws_detail {
// Minimal SHA-1 (FIPS 180-1) for the handshake accept value only.
// Not for any security purpose beyond RFC 6455 sec. 4.2.2.
inline void sha1(const uint8_t* data, size_t len, uint8_t digest[20]) {
  uint32_t h[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u,
                   0xC3D2E1F0u};
  const uint64_t bit_len = static_cast<uint64_t>(len) * 8;
  // Process in 64-byte blocks with padding appended virtually.
  const size_t total = ((len + 9 + 63) / 64) * 64;
  auto byte_at = [&](size_t i) -> uint8_t {
    if (i < len) return data[i];
    if (i == len) return 0x80;
    if (i >= total - 8) {
      return static_cast<uint8_t>(bit_len >> (8 * (total - 1 - i)));
    }
    return 0;
  };
  for (size_t block = 0; block < total; block += 64) {
    uint32_t w[80];
    for (int i = 0; i < 16; ++i) {
      w[i] = (static_cast<uint32_t>(byte_at(block + 4 * i)) << 24) |
             (static_cast<uint32_t>(byte_at(block + 4 * i + 1)) << 16) |
             (static_cast<uint32_t>(byte_at(block + 4 * i + 2)) << 8) |
             static_cast<uint32_t>(byte_at(block + 4 * i + 3));
    }
    for (int i = 16; i < 80; ++i) {
      const uint32_t v = w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16];
      w[i] = (v << 1) | (v >> 31);
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; ++i) {
      uint32_t f, k;
      if (i < 20) {
        f = (b & c) | ((~b) & d);
        k = 0x5A827999u;
      } else if (i < 40) {
        f = b ^ c ^ d;
        k = 0x6ED9EBA1u;
      } else if (i < 60) {
        f = (b & c) | (b & d) | (c & d);
        k = 0x8F1BBCDCu;
      } else {
        f = b ^ c ^ d;
        k = 0xCA62C1D6u;
      }
      const uint32_t tmp = ((a << 5) | (a >> 27)) + f + e + k + w[i];
      e = d;
      d = c;
      c = (b << 30) | (b >> 2);
      b = a;
      a = tmp;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
  }
  for (int i = 0; i < 5; ++i) {
    digest[4 * i] = static_cast<uint8_t>(h[i] >> 24);
    digest[4 * i + 1] = static_cast<uint8_t>(h[i] >> 16);
    digest[4 * i + 2] = static_cast<uint8_t>(h[i] >> 8);
    digest[4 * i + 3] = static_cast<uint8_t>(h[i]);
  }
}
}  // namespace ws_detail

// Expected Sec-WebSocket-Accept value for a given Sec-WebSocket-Key
// (RFC 6455 sec. 4.2.2).  Pure; host-tested against the RFC example.
inline std::string wsAcceptKey(const std::string& sec_websocket_key) {
  const std::string material =
      sec_websocket_key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
  uint8_t digest[20];
  ws_detail::sha1(reinterpret_cast<const uint8_t*>(material.data()),
                  material.size(), digest);
  return wsBase64Encode(digest, sizeof(digest));
}

// ------------------------------------------------------- TLS options
// Shared shape with http_get.hpp (kept as separate types so each header
// stands alone; keep the fields in sync).
enum class WsTlsVerify {
  kBuiltinBundle,     // core 4.0.0 Mozilla bundle (default, verified)
  kCustomBundle,      // caller-supplied esp_crt_bundle-format bundle
  kCustomPem,         // caller-supplied root CA PEM (setCACert)
  kInsecureExplicit,  // setInsecure(): NO verification.  Explicit opt-in
                      // only; never a fallback.  Do not use for the EEW
                      // inputs (inputs-spec sec. 10).
};

struct WsTlsOptions {
  WsTlsVerify verify = WsTlsVerify::kBuiltinBundle;
  const uint8_t* bundle = nullptr;  // kCustomBundle only; must outlive use
  size_t bundle_size = 0;
  const char* ca_pem = nullptr;  // kCustomPem only; must outlive use
};

#if defined(ARDUINO)
// ------------------------------------------------------------ client
// Socket client.  One instance per connection (P2PQuake, Wolfx).  Not
// thread-safe: drive connect/poll/sendPing from a single task (the EEW
// receive task).  Reconnect policy (backoff 3 s -> 30 s, ping 30 s) is
// the caller's, mirroring Python; poll() returning -1 is the signal.

}  // namespace jpeq_fetch

#include <WiFiClientSecure.h>
#include <esp_random.h>
#include <esp_timer.h>

namespace jpeq_fetch {

class WsClient {
 public:
  struct Options {
    WsTlsOptions tls;
    uint32_t connect_timeout_ms = 5000;
    uint32_t handshake_timeout_ms = 10000;
    size_t max_message_bytes = kWsDefaultMaxMessageBytes;
    const char* user_agent = "JPEQLITE/0.1";
    // Extra request header lines, each ending in \r\n, or nullptr.
    const char* extra_headers = nullptr;
  };

  // payload: one complete (reassembled) message.  is_text=false for
  // binary messages (the EEW inputs are text; callers drop binary).
  // recv_complete_us: esp_timer_get_time() taken when the final frame
  // of the message was complete in the receive buffer -- this is the
  // t0 stamp for offer_network_eew_timed().
  using MessageCallback = std::function<void(
      const std::string& payload, bool is_text, int64_t recv_complete_us)>;

  struct Stats {
    uint32_t messages = 0;
    uint32_t binary_messages = 0;
    uint32_t pings_received = 0;
    uint32_t pongs_received = 0;
    uint32_t pings_sent = 0;
    uint32_t protocol_errors = 0;
    uint32_t oversize_dropped = 0;
    int64_t last_rx_us = 0;    // any frame
    int64_t last_pong_us = 0;
    int close_code = -1;       // from peer close frame, -1 if none
  };

  WsClient() : WsClient(Options()) {}
  explicit WsClient(Options options)
      : options_(options), assembler_(options.max_message_bytes) {}

  WsClient(const WsClient&) = delete;
  WsClient& operator=(const WsClient&) = delete;

  // TLS connect + HTTP upgrade.  Blocking, bounded by the timeouts in
  // Options.  path includes query if any, e.g. "/v2/ws".
  bool connect(const char* host, const char* path, uint16_t port = 443) {
    disconnect(false);
    if (host == nullptr || host[0] == '\0' || path == nullptr ||
        path[0] != '/') {
      return false;
    }
    last_connect_error_ = "ok";
    last_http_status_ = 0;
    if (!applyTlsOptions()) {
      last_connect_error_ = "tls-config";
      return false;  // misconfiguration: fail closed
    }
    // setHandshakeTimeout() takes seconds in core 4.0.0.
    client_.setHandshakeTimeout(
        (options_.connect_timeout_ms + 999) / 1000);
    if (!client_.connect(host, port,
                         static_cast<int32_t>(options_.connect_timeout_ms))) {
      last_connect_error_ = "tcp/tls-connect";
      client_.stop();
      return false;
    }
    if (!doHandshake(host, path, port)) {
      if (last_connect_error_[0] == 'o') last_connect_error_ = "handshake";
      client_.stop();
      return false;
    }
    open_ = true;
    stats_.close_code = -1;
    stats_.last_rx_us = esp_timer_get_time();
    return true;
  }

  bool connectUrl(const char* url) {
    WsUrlParts parts;
    if (!parseWsUrl(url, parts) || !parts.tls) return false;  // wss only
    return connect(parts.host.c_str(), parts.path.c_str(), parts.port);
  }

  void disconnect(bool send_close = true) {
    if (open_ && send_close) {
      const uint8_t code[2] = {0x03, 0xE8};  // 1000 normal closure
      sendFrame(kWsClose, code, sizeof(code));
    }
    open_ = false;
    rx_.clear();
    assembler_.reset();
    client_.stop();
  }

  bool connected() const { return open_; }
  // Why the last connect() failed: stage name plus, for the HTTP
  // upgrade, the status code.  Connect failures repeated for
  // tens of minutes on device with no reason recorded
  // (2026-12-14), which made the cause unidentifiable from logs.
  const char* lastConnectError() const { return last_connect_error_; }
  int lastHttpStatus() const { return last_http_status_; }
  const Stats& stats() const { return stats_; }

  // Masked ping; payload <= 125 bytes.  Caller sends every 30 s
  // (Python ping_interval=30) and watches stats().last_pong_us /
  // last_rx_us for liveness.
  bool sendPing(const uint8_t* payload = nullptr, size_t len = 0) {
    if (!open_ || len > kWsMaxControlPayload) return false;
    if (!sendFrame(kWsPing, payload, len)) return false;
    ++stats_.pings_sent;
    return true;
  }

  // Masked single-frame text send (not needed by the EEW inputs, which
  // are receive-only; present for completeness/testing).  Capped at
  // max_message_bytes.
  bool sendText(const std::string& text) {
    if (!open_ || text.size() > options_.max_message_bytes) return false;
    return sendFrame(kWsText,
                     reinterpret_cast<const uint8_t*>(text.data()),
                     text.size());
  }

  // Non-blocking receive step.  Reads at most max_bytes_per_poll bytes
  // from the socket, then dispatches every complete message through
  // cb (ping is answered with pong, close is echoed).  Returns the
  // number of messages dispatched, 0 if none, or -1 when the
  // connection is closed or broken -- the caller then applies its
  // reconnect backoff.  Call in a loop with a short task delay; a
  // single call never waits for more bytes.
  int poll(const MessageCallback& cb,
           size_t max_bytes_per_poll = 16 * 1024) {
    if (!open_) return -1;
    size_t budget = max_bytes_per_poll;
    uint8_t buf[1024];
    while (budget > 0) {
      const int avail = client_.available();
      if (avail <= 0) break;
      size_t want = static_cast<size_t>(avail);
      if (want > sizeof(buf)) want = sizeof(buf);
      if (want > budget) want = budget;
      const int got = client_.read(buf, want);
      if (got <= 0) break;
      // rx_ bound: one header + one max message + slack for a following
      // control frame.  Anything beyond means the peer is not honouring
      // frame boundaries we can accept; drop the connection.
      if (rx_.size() + static_cast<size_t>(got) >
          options_.max_message_bytes + kWsMaxHeaderBytes +
              kWsMaxControlPayload + kWsMaxHeaderBytes) {
        ++stats_.oversize_dropped;
        disconnect(false);
        return -1;
      }
      rx_.append(reinterpret_cast<const char*>(buf),
                 static_cast<size_t>(got));
      budget -= static_cast<size_t>(got);
    }

    int dispatched = 0;
    for (;;) {
      if (rx_.size() < 2) break;
      WsFrameHeader hdr;
      const WsParseResult pr = parseWsFrameHeader(
          reinterpret_cast<const uint8_t*>(rx_.data()), rx_.size(),
          options_.max_message_bytes, hdr);
      if (pr == WsParseResult::kNeedMore) break;
      if (pr == WsParseResult::kError || hdr.masked) {
        // hdr.masked: server frames must not be masked (RFC 6455 5.1).
        ++stats_.protocol_errors;
        disconnect(false);
        return -1;  // any messages were already delivered via cb
      }
      if (rx_.size() < hdr.header_len + hdr.payload_len) break;
      const uint8_t* payload =
          reinterpret_cast<const uint8_t*>(rx_.data()) + hdr.header_len;
      const size_t payload_len = static_cast<size_t>(hdr.payload_len);
      const int64_t now_us = esp_timer_get_time();
      stats_.last_rx_us = now_us;

      bool peer_closed = false;
      if (hdr.opcode == kWsPing) {
        ++stats_.pings_received;
        // Copy payload before erasing; pong must echo it (RFC 6455 5.5.3).
        uint8_t echo[kWsMaxControlPayload];
        if (payload_len > 0) std::memcpy(echo, payload, payload_len);
        rx_.erase(0, hdr.header_len + payload_len);
        if (!sendFrame(kWsPong, echo, payload_len)) {
          disconnect(false);
          return -1;  // any messages were already delivered via cb
        }
        continue;
      }
      if (hdr.opcode == kWsPong) {
        ++stats_.pongs_received;
        stats_.last_pong_us = now_us;
        rx_.erase(0, hdr.header_len + payload_len);
        continue;
      }
      if (hdr.opcode == kWsClose) {
        if (payload_len >= 2) {
          stats_.close_code = (payload[0] << 8) | payload[1];
        }
        rx_.erase(0, hdr.header_len + payload_len);
        peer_closed = true;
      } else {
        const WsMessageAssembler::Result ar =
            assembler_.feed(hdr.fin, hdr.opcode, payload, payload_len);
        rx_.erase(0, hdr.header_len + payload_len);
        if (ar == WsMessageAssembler::Result::kError) {
          ++stats_.protocol_errors;
          disconnect(false);
          return -1;  // any messages were already delivered via cb
        }
        if (ar == WsMessageAssembler::Result::kComplete) {
          ++stats_.messages;
          if (!assembler_.isText()) ++stats_.binary_messages;
          if (cb) cb(assembler_.data(), assembler_.isText(), now_us);
          assembler_.reset();
          ++dispatched;
        }
        continue;
      }
      if (peer_closed) {
        disconnect(true);  // echo close, then drop
        return -1;  // any messages were already delivered via cb
      }
    }

    if (!client_.connected()) {
      // Socket closed by peer without a close frame (or TLS error).
      // Complete frames already buffered were dispatched above; a
      // partial frame in rx_ is lost with the connection.
      disconnect(false);
      return -1;  // any messages were already delivered via cb
    }
    return dispatched;
  }

 private:
  bool applyTlsOptions() {
    static const char* kAlpnHttp11[] = {"http/1.1", nullptr};
    client_.setAlpnProtocols(kAlpnHttp11);
    switch (options_.tls.verify) {
      case WsTlsVerify::kBuiltinBundle:
        client_.useBuiltinCACertBundle();
        return true;
      case WsTlsVerify::kCustomBundle:
        if (options_.tls.bundle == nullptr ||
            options_.tls.bundle_size == 0) {
          return false;
        }
        client_.setCACertBundle(options_.tls.bundle,
                                options_.tls.bundle_size);
        return true;
      case WsTlsVerify::kCustomPem:
        if (options_.tls.ca_pem == nullptr) return false;
        client_.setCACert(options_.tls.ca_pem);
        return true;
      case WsTlsVerify::kInsecureExplicit:
        client_.setInsecure();  // TODO-free zone: only on explicit opt-in
        return true;
    }
    return false;
  }

  bool sendFrame(uint8_t opcode, const uint8_t* payload, size_t len) {
    uint32_t r = esp_random();
    uint8_t mask_key[4];
    std::memcpy(mask_key, &r, 4);
    std::string frame;
    if (!encodeWsFrame(opcode, payload, len, mask_key, frame)) return false;
    const size_t written = client_.write(
        reinterpret_cast<const uint8_t*>(frame.data()), frame.size());
    return written == frame.size();
  }

  bool doHandshake(const char* host, const char* path, uint16_t port) {
    uint8_t nonce[16];
    for (size_t i = 0; i < sizeof(nonce); i += 4) {
      const uint32_t r = esp_random();
      std::memcpy(nonce + i, &r, 4);
    }
    const std::string key = wsBase64Encode(nonce, sizeof(nonce));
    std::string req;
    req.reserve(384);
    req += "GET ";
    req += path;
    req += " HTTP/1.1\r\nHost: ";
    req += host;
    if (port != 443) {
      req += ':';
      req += std::to_string(port);
    }
    req += "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n";
    req += "Sec-WebSocket-Key: ";
    req += key;
    req += "\r\nSec-WebSocket-Version: 13\r\n";
    if (options_.user_agent != nullptr) {
      req += "User-Agent: ";
      req += options_.user_agent;
      req += "\r\n";
    }
    if (options_.extra_headers != nullptr) req += options_.extra_headers;
    req += "\r\n";
    if (client_.write(reinterpret_cast<const uint8_t*>(req.data()),
                      req.size()) != req.size()) {
      return false;
    }

    // Read the upgrade response head, capped and deadline-bounded.
    // Bytes past the head belong to the frame stream and are kept.
    std::string resp;
    const int64_t deadline_us =
        esp_timer_get_time() +
        static_cast<int64_t>(options_.handshake_timeout_ms) * 1000;
    size_t head_end = std::string::npos;
    uint8_t buf[512];
    while (esp_timer_get_time() < deadline_us) {
      const int avail = client_.available();
      if (avail > 0) {
        size_t want = static_cast<size_t>(avail);
        if (want > sizeof(buf)) want = sizeof(buf);
        const int got = client_.read(buf, want);
        if (got <= 0) return false;
        resp.append(reinterpret_cast<const char*>(buf),
                    static_cast<size_t>(got));
        if (resp.size() > kWsMaxHandshakeBytes + options_.max_message_bytes) {
          return false;
        }
        head_end = resp.find("\r\n\r\n");
        if (head_end != std::string::npos) break;
        if (resp.size() > kWsMaxHandshakeBytes) return false;
      } else {
        if (!client_.connected()) return false;
        delay(1);
      }
    }
    if (head_end == std::string::npos) {
      last_connect_error_ = "handshake-timeout/closed";
      return false;
    }
    const std::string head = resp.substr(0, head_end);
    rx_ = resp.substr(head_end + 4);  // early frames, if any

    // Status line must be 101.
    if (head.compare(0, 5, "HTTP/") != 0) return false;
    const size_t sp = head.find(' ');
    if (sp != std::string::npos)
      last_http_status_ = std::atoi(head.c_str() + sp + 1);
    if (sp == std::string::npos ||
        head.compare(sp + 1, 3, "101") != 0) {
      last_connect_error_ = "http-status";
      return false;
    }
    // Sec-WebSocket-Accept must match the key we sent.
    const std::string expected = wsAcceptKey(key);
    bool accept_ok = false;
    size_t line_pos = head.find("\r\n");
    while (line_pos != std::string::npos) {
      const size_t start = line_pos + 2;
      const size_t end = head.find("\r\n", start);
      const std::string line = head.substr(
          start, end == std::string::npos ? std::string::npos : end - start);
      const size_t colon = line.find(':');
      if (colon != std::string::npos) {
        std::string name = line.substr(0, colon);
        for (char& c : name) {
          if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        }
        if (name == "sec-websocket-accept") {
          size_t vstart = colon + 1;
          while (vstart < line.size() &&
                 (line[vstart] == ' ' || line[vstart] == '\t')) {
            ++vstart;
          }
          size_t vend = line.size();
          while (vend > vstart &&
                 (line[vend - 1] == ' ' || line[vend - 1] == '\t')) {
            --vend;
          }
          accept_ok = (line.compare(vstart, vend - vstart, expected) == 0);
        }
      }
      if (end == std::string::npos) break;
      line_pos = end;
    }
    if (!accept_ok) last_connect_error_ = "accept-mismatch";
    return accept_ok;
  }

  Options options_;
  WiFiClientSecure client_;
  WsMessageAssembler assembler_;
  std::string rx_;
  bool open_ = false;
  Stats stats_;
  const char* last_connect_error_ = "none";
  int last_http_status_ = 0;
};

}  // namespace jpeq_fetch
#else
}  // namespace jpeq_fetch
#endif  // ARDUINO

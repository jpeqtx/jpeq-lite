// http_get.hpp -- bounded HTTPS GET for JPEQ Lite (ESP32-S3).
//
// Purpose: the polling inputs -- JMA warning R8 JSON (58 offices, 60 s),
// JMA XML feeds and individual telegrams (www.data.jma.go.jp, 60 s),
// P2PQuake history, tsunami JSON.  Timeouts mirror the Python JPEQ
// defaults: connect 5 s, read 15 s (inputs-spec-v0.1.md sec. 1).
//
// This is a blocking call and must run in its own task, never in the EEW
// receive task; every wait inside is deadline-bounded so the worst case
// is known (see HttpGetOptions::total_timeout_ms).
//
// Structure: URL parsing, redirect resolution, response-head parsing
// and the chunked-transfer decoder are pure C++17 and host-tested
// (firmware/fetch_test.cpp).  The socket part is compiled only under
// ARDUINO and uses WiFiClientSecure from ESP32 Arduino core 4.0.0.
//
// Certificate verification: same policy as ws_client.hpp -- the core's
// built-in Mozilla CA bundle by default, no silent fallback to
// unverified TLS.  See src/fetch/README.md.
//
// Bounds: response head capped at 8 KiB, body capped by the caller
// (default 256 KiB) with a truncated flag instead of unbounded growth,
// redirects capped (default 3, as specified), https -> http downgrade
// refused unless explicitly allowed.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <string>

namespace jpeq_fetch {

inline constexpr size_t kHttpMaxHeadBytes = 8 * 1024;
inline constexpr size_t kHttpDefaultMaxBodyBytes = 256 * 1024;
inline constexpr int kHttpDefaultMaxRedirects = 3;

// ------------------------------------------------------------ URL parse
struct HttpUrlParts {
  bool tls = true;
  std::string host;
  uint16_t port = 443;
  std::string path = "/";  // path + query, always starts with '/'
};

// Parse http:// or https:// URLs.  No userinfo; fragment stripped.
// Pure; host-tested.
inline bool parseHttpUrl(const char* url, HttpUrlParts& out) {
  if (url == nullptr) return false;
  const std::string u(url);
  size_t pos = 0;
  if (u.compare(0, 8, "https://") == 0) {
    out.tls = true;
    out.port = 443;
    pos = 8;
  } else if (u.compare(0, 7, "http://") == 0) {
    out.tls = false;
    out.port = 80;
    pos = 7;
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

inline std::string httpUrlToString(const HttpUrlParts& p) {
  std::string u = p.tls ? "https://" : "http://";
  u += p.host;
  const uint16_t default_port = p.tls ? 443 : 80;
  if (p.port != default_port) {
    u += ':';
    u += std::to_string(p.port);
  }
  u += p.path;
  return u;
}

// Resolve a redirect Location against the current URL (RFC 3986
// sec. 5.3, restricted to what these endpoints produce): absolute URL,
// scheme-relative //host/path, absolute path, query-only, and relative
// path merged into the base directory.  Dot segments are not normalised
// (none of the JMA/P2PQuake endpoints emit them; the server resolves
// them if present).  Pure; host-tested.
inline bool resolveHttpRedirect(const HttpUrlParts& base,
                                const std::string& location,
                                HttpUrlParts& out) {
  if (location.empty()) return false;
  if (location.compare(0, 8, "https://") == 0 ||
      location.compare(0, 7, "http://") == 0) {
    return parseHttpUrl(location.c_str(), out);
  }
  out = base;
  if (location.compare(0, 2, "//") == 0) {
    const std::string u = (base.tls ? "https:" : "http:") + location;
    return parseHttpUrl(u.c_str(), out);
  }
  std::string loc = location;
  const size_t hash = loc.find('#');
  if (hash != std::string::npos) loc.resize(hash);
  if (loc.empty()) return false;
  if (loc[0] == '/') {
    out.path = loc;
  } else if (loc[0] == '?') {
    const size_t q = base.path.find('?');
    out.path = base.path.substr(0, q) + loc;
  } else {
    const size_t slash = base.path.rfind('/');
    const std::string dir =
        (slash == std::string::npos) ? "/" : base.path.substr(0, slash + 1);
    out.path = dir + loc;
  }
  return true;
}

// ------------------------------------------------- response head parse
struct HttpResponseHead {
  int status = 0;
  bool chunked = false;
  int64_t content_length = -1;  // -1: absent (read until close)
  std::string location;         // redirect target, empty if absent
  bool connection_close = false;  // Connection: close (no reuse)
};

enum class HttpParseResult { kNeedMore, kOk, kError };

namespace http_detail {
inline std::string lowerAscii(std::string s) {
  for (char& c : s) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return s;
}
inline std::string trim(const std::string& s) {
  size_t b = 0;
  while (b < s.size() && (s[b] == ' ' || s[b] == '\t')) ++b;
  size_t e = s.size();
  while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t')) --e;
  return s.substr(b, e - b);
}
}  // namespace http_detail

// Parse a response head from buf[0..len).  On kOk, head_len is the
// number of bytes the head occupied including the final CRLFCRLF; body
// bytes may already follow in the same buffer.  Header names are
// case-insensitive; only status, Transfer-Encoding, Content-Length and
// Location are extracted.  Pure; host-tested.
inline HttpParseResult parseHttpResponseHead(const char* buf, size_t len,
                                             HttpResponseHead& out,
                                             size_t& head_len) {
  head_len = 0;
  const std::string s(buf, len);
  const size_t end = s.find("\r\n\r\n");
  if (end == std::string::npos) {
    return len > kHttpMaxHeadBytes ? HttpParseResult::kError
                                   : HttpParseResult::kNeedMore;
  }
  head_len = end + 4;
  const std::string head = s.substr(0, end);
  // Status line: HTTP/x.y SP code ...
  if (head.compare(0, 5, "HTTP/") != 0) return HttpParseResult::kError;
  const size_t sp = head.find(' ');
  if (sp == std::string::npos || sp + 4 > head.size()) {
    return HttpParseResult::kError;
  }
  int status = 0;
  for (size_t i = sp + 1; i < sp + 4; ++i) {
    if (head[i] < '0' || head[i] > '9') return HttpParseResult::kError;
    status = status * 10 + (head[i] - '0');
  }
  out = HttpResponseHead();
  out.status = status;
  size_t line_pos = head.find("\r\n");
  while (line_pos != std::string::npos) {
    const size_t start = line_pos + 2;
    const size_t eol = head.find("\r\n", start);
    const std::string line = head.substr(
        start, eol == std::string::npos ? std::string::npos : eol - start);
    const size_t colon = line.find(':');
    if (colon != std::string::npos) {
      const std::string name =
          http_detail::lowerAscii(http_detail::trim(line.substr(0, colon)));
      const std::string value = http_detail::trim(line.substr(colon + 1));
      if (name == "transfer-encoding") {
        if (http_detail::lowerAscii(value).find("chunked") !=
            std::string::npos) {
          out.chunked = true;
        }
      } else if (name == "content-length") {
        int64_t v = 0;
        bool ok = !value.empty();
        for (char c : value) {
          if (c < '0' || c > '9') {
            ok = false;
            break;
          }
          v = v * 10 + (c - '0');
          if (v > (int64_t{1} << 40)) {  // implausible; treat as absent
            ok = false;
            break;
          }
        }
        if (ok) out.content_length = v;
      } else if (name == "location") {
        out.location = value;
      } else if (name == "connection") {
        if (http_detail::lowerAscii(value).find("close") !=
            std::string::npos) {
          out.connection_close = true;
        }
      }
    }
    if (eol == std::string::npos) break;
    line_pos = eol;
  }
  return HttpParseResult::kOk;
}

// ---------------------------------------------------- chunked decoding
// Streaming decoder for Transfer-Encoding: chunked (RFC 9112 sec. 7.1).
// Feed arbitrary byte splits; decoded bytes are appended to out, but
// never beyond cap -- hitting the cap sets truncated() and further
// decoded bytes are counted and discarded, so the caller can drain or
// abort as it prefers.  Chunk extensions and trailers are accepted and
// ignored.  Pure; host-tested byte-by-byte.
class ChunkedDecoder {
 public:
  enum class Result { kNeedMore, kDone, kError };

  explicit ChunkedDecoder(size_t cap) : cap_(cap) {}

  bool truncated() const { return truncated_; }
  size_t decodedBytes() const { return decoded_; }  // incl. discarded

  Result feed(const uint8_t* data, size_t len, std::string& out) {
    size_t pos = 0;
    while (pos < len) {
      switch (state_) {
        case State::kSizeLine: {
          const uint8_t c = data[pos++];
          if (c == '\n') {
            if (!parseSizeLine()) return Result::kError;
            line_.clear();
            state_ = (remaining_ == 0) ? State::kTrailers : State::kData;
          } else if (c != '\r') {
            line_.push_back(static_cast<char>(c));
            if (line_.size() > 64) return Result::kError;  // size+extensions
          }
          break;
        }
        case State::kData: {
          size_t take = len - pos;
          if (take > remaining_) take = static_cast<size_t>(remaining_);
          appendCapped(data + pos, take, out);
          decoded_ += take;
          remaining_ -= take;
          pos += take;
          if (remaining_ == 0) state_ = State::kDataCrLf;
          break;
        }
        case State::kDataCrLf: {
          const uint8_t c = data[pos++];
          if (c == '\n') {
            state_ = State::kSizeLine;
          } else if (c != '\r') {
            return Result::kError;
          }
          break;
        }
        case State::kTrailers: {
          const uint8_t c = data[pos++];
          if (c == '\n') {
            if (line_.empty()) {
              state_ = State::kDone;
              return Result::kDone;
            }
            line_.clear();
          } else if (c != '\r') {
            line_.push_back(static_cast<char>(c));
            if (line_.size() > 1024) return Result::kError;
          }
          break;
        }
        case State::kDone:
          return Result::kDone;
      }
    }
    return state_ == State::kDone ? Result::kDone : Result::kNeedMore;
  }

 private:
  enum class State { kSizeLine, kData, kDataCrLf, kTrailers, kDone };

  bool parseSizeLine() {
    // Hex size, optionally followed by ";extensions".
    uint64_t v = 0;
    size_t i = 0;
    bool any = false;
    for (; i < line_.size(); ++i) {
      const char c = line_[i];
      int digit;
      if (c >= '0' && c <= '9') {
        digit = c - '0';
      } else if (c >= 'a' && c <= 'f') {
        digit = c - 'a' + 10;
      } else if (c >= 'A' && c <= 'F') {
        digit = c - 'A' + 10;
      } else {
        break;
      }
      any = true;
      v = (v << 4) | static_cast<uint64_t>(digit);
      if (v > (uint64_t{1} << 40)) return false;
    }
    if (!any) return false;
    if (i < line_.size() && line_[i] != ';' && line_[i] != ' ' &&
        line_[i] != '\t') {
      return false;
    }
    remaining_ = v;
    return true;
  }

  // cap_ bounds the total bytes ever appended, across feeds, so the
  // caller may drain `out` between feeds (streaming) without the cap
  // resetting.
  void appendCapped(const uint8_t* data, size_t len, std::string& out) {
    if (appended_ >= cap_) {
      if (len > 0) truncated_ = true;
      return;
    }
    size_t take = cap_ - appended_;
    if (take > len) take = len;
    out.append(reinterpret_cast<const char*>(data), take);
    appended_ += take;
    if (take < len) truncated_ = true;
  }

  size_t cap_;
  State state_ = State::kSizeLine;
  std::string line_;
  uint64_t remaining_ = 0;
  size_t decoded_ = 0;
  size_t appended_ = 0;
  bool truncated_ = false;
};


// ------------------------------------------------- retry policy (pure)
// Python request_with_retry parity: only transport exceptions are
// retried, never an HTTP status response.  Backoff before the next
// attempt is 1 s, then 2 s (backoff * 2^attempt, attempt from 0).
// Attempts per caller: R8 office 3; XML feed/detail, volcano, river,
// megaquake, typhoon feed/detail, tsunami, history 2.
enum class HttpGetError {
  kNone,
  kBadUrl,
  kTlsConfig,       // TLS options misconfigured; failed closed
  kConnect,         // DNS / TCP / TLS handshake failure
  kTimeout,
  kProtocol,        // malformed response head or chunked body
  kTooManyRedirects,
  kDowngradeRefused,
  kAbortedByCallback,
};

// True when the failure is a transport exception in Python terms
// (connection error / timeout / broken chunked stream).  A received
// HTTP status (error == kNone, any status), a bad URL, TLS
// misconfiguration, redirect refusal and callback abort (local OOM /
// truncation) are never retried.
inline bool httpIsTransportError(HttpGetError error) {
  return error == HttpGetError::kConnect ||
         error == HttpGetError::kTimeout ||
         error == HttpGetError::kProtocol;
}

inline bool httpShouldRetry(HttpGetError error, int status,
                            bool truncated, int attempt,
                            int max_attempts) {
  (void)status;  // a status response is never retried
  if (truncated) return false;
  if (attempt + 1 >= max_attempts) return false;
  return httpIsTransportError(error);
}

// Sleep before retrying after attempt `attempt` (0-based): 1 s, 2 s.
inline uint32_t httpRetryBackoffMs(int attempt) {
  return attempt <= 0 ? 1000u : (1000u << attempt);
}

// ------------------------------------------- TLS session budget (pure)
// Measured on the spare unit 2026-12-14..16 (serial log
// jpeqlite-serial-20261214-185010.log): with the P2PQuake TLS
// WebSocket held, a fetch handshake that also had another host's
// keep-alive fetch session held failed intermittently with
// PSA_ERROR_INSUFFICIENT_MEMORY (-141) once the internal heap's
// largest free block fell to 14,324 B (free heap still ~51 KiB;
// all 10,149 fetch failures in that log are tls_err=-141 at
// max=14324).  The R8 sweep (www.jma.go.jp, handshaking while the
// www.data.jma.go.jp session from extra.xml was held) then failed
// all 58 offices x 3 attempts, 174 sweeps, because no attempt ever
// closed the other session to make room.  Handshakes with no other
// fetch session held (first fetch of a cycle, Wolfx/Discord/SMTP
// after close-all) kept succeeding in the same log.
//
// Policy: at most one fetch TLS session is open at a time.  The
// two EEW WebSockets (P2PQuake + Wolfx) are held simultaneously
// (2026-12-17, Python parity), so a fetch handshake is the third
// TLS context; whether three contexts fit is heap-state
// dependent.  When one does not fit, the fetch job itself fails
// into its host backoff (2026-12-25: the EEW routes are never
// dropped for a non-EEW handshake; see tlsOomDisposition below).
// Before a TLS fetch to
// `target_host`, every open session for a different host is
// closed; the target host's own session is left alone (reused, or
// closed by HttpSession::get itself before a fresh handshake).
// Enforcing this on reuse too, not only on a predicted handshake,
// covers the stale keep-alive path: a reused session that turns
// out dead re-handshakes inside get(), and by then no other
// session is held.  A plain-http target adds no TLS context, so
// it closes nothing.
inline bool fetchSessionShouldClose(const char* slot_host,
                                    bool slot_open,
                                    const char* target_host,
                                    bool target_tls) {
  if (!target_tls || !slot_open) return false;
  if (slot_host == nullptr || target_host == nullptr) return true;
  return std::strcmp(slot_host, target_host) != 0;
}

// WiFiClientSecure::lastError value for a handshake that ran out
// of internal heap (PSA_ERROR_INSUFFICIENT_MEMORY).
inline constexpr int kTlsOomErrorCode = -141;

inline bool isTlsOomError(int tls_error_code) {
  return tls_error_code == kTlsOomErrorCode;
}

// Sweep guard: after this many consecutive offices fail with the
// TLS-OOM handshake error, the remaining offices would each retry
// the same handshake into the same heap state (measured: 58/58
// offices, ~187 s of net_task time per sweep).  Abort the sweep
// and count it as a complete failure instead; the next cycle
// retries from a closed-session state.  A single office failing
// (or non-OOM failures) never aborts: mid-sweep recovery is real
// (partial-failure sweeps in the same log).
inline constexpr int kFetchSweepTlsOomAbortAfter = 3;

inline bool fetchSweepShouldAbort(int consecutive_tls_oom_failures) {
  return consecutive_tls_oom_failures >= kFetchSweepTlsOomAbortAfter;
}

// Exponential backoff for a failing fetch host (2026-12-22
// audit: JMA feed/R8 fetch failed on TLS heap exhaustion for
// ~41 hours at full cadence, ~500 failure log lines/hour,
// with no self-recovery spacing).  Consecutive transport
// failures stretch the retry interval 60s -> 120s -> 240s ->
// 300s (cap); any success resets it.  The cap keeps a
// recovered network path noticed within 5 minutes, and the
// spacing stops repeated TLS handshakes into a starved heap
// from keeping it fragmented.  Pure logic; host-tested.
class FetchBackoff {
 public:
  static constexpr uint32_t kBaseMs = 60000;
  static constexpr uint32_t kCapMs = 300000;

  bool allows(uint32_t now_ms) const {
    return failures_ == 0 ||
           static_cast<int32_t>(now_ms - next_allowed_ms_) >= 0;
  }
  void note_failure(uint32_t now_ms) {
    ++failures_;
    uint32_t delay = kBaseMs;
    for (uint32_t i = 1; i < failures_ && delay < kCapMs; ++i) {
      delay *= 2;
      if (delay > kCapMs) delay = kCapMs;
    }
    next_allowed_ms_ = now_ms + delay;
  }
  void note_success() {
    failures_ = 0;
    next_allowed_ms_ = 0;
  }
  uint32_t failures() const { return failures_; }
  uint32_t remaining_ms(uint32_t now_ms) const {
    if (allows(now_ms)) return 0;
    return next_allowed_ms_ - now_ms;
  }

 private:
  uint32_t failures_ = 0;
  uint32_t next_allowed_ms_ = 0;
};

// Aggregates repetitive fetch-failure log lines: the first
// failure logs at once, then at most one summary per period
// carrying the suppressed count.  A success after failures
// also logs once (recovery), so the record shows the outage
// span without ~500 lines/hour (2026-12-22 audit).
class FetchLogGate {
 public:
  explicit FetchLogGate(uint32_t period_ms = 600000)
      : period_ms_(period_ms) {}
  bool should_log_failure(uint32_t now_ms) {
    ++total_failures_;
    if (!started_ || now_ms - last_log_ms_ >= period_ms_) {
      started_ = true;
      last_log_ms_ = now_ms;
      last_suppressed_ = suppressed_;
      suppressed_ = 0;
      return true;
    }
    ++suppressed_;
    return false;
  }
  // True once, on the first success after any failure.
  bool should_log_recovery() {
    if (total_failures_ == 0) return false;
    total_failures_ = 0;
    suppressed_ = 0;
    started_ = false;
    return true;
  }
  uint32_t suppressed() const { return last_suppressed_; }

 private:
  uint32_t period_ms_;
  bool started_ = false;
  uint32_t last_log_ms_ = 0;
  uint32_t suppressed_ = 0;
  uint32_t last_suppressed_ = 0;
  uint32_t total_failures_ = 0;
};

// Simultaneous EEW hold (2026-12-17): P2PQuake and Wolfx are both
// held, first arrival wins, and the shared EewGate dedup
// (eventId:serial, the same JMA event id on both routes) drops
// the second copy.  That makes every other TLS handshake
// (fetch, Discord, OTA) the third context next to the two
// WebSockets.
//
// Until 0.2.17 a third-context PSA -141 made Wolfx disconnect
// for 30 minutes.  That traded the only forecast-form EEW route
// for a non-EEW job and missed real EEWs (2026-12-22 Kumamoto,
// 2026-12-24 Nanyo).  Python has no yield: its EEW sockets live
// in their own threads and a failed fetch simply fails.  From
// 0.2.18 the disposition of a -141 is always on the job side:
// the fetch/Discord/OTA job fails or defers, both EEW sockets
// stay connected, and Wolfx reconnect is governed only by its
// own socket state and backoff.  This function deliberately
// takes no socket-state argument: no combination of EEW-route
// state can turn a job failure into an EEW-route disconnect.
enum class TlsOomDisposition {
  kNotTlsOom,   // some other failure; caller's normal handling
  kJobDefers,   // TLS heap OOM: this job fails/defers, EEW stays
};

inline TlsOomDisposition tlsOomDisposition(int tls_error_code) {
  return isTlsOomError(tls_error_code)
             ? TlsOomDisposition::kJobDefers
             : TlsOomDisposition::kNotTlsOom;
}

// Fetch retry decision with the TLS error code: a -141 is never
// retried into the same heap state.  The logical GET fails at
// once and the caller puts the host into FetchBackoff, so the
// next attempt is minutes later, not a 1 s re-handshake that
// churns the heap the EEW sockets live in.  Other transport
// failures keep the Python request_with_retry shape.
inline bool httpShouldRetry(HttpGetError error, int status,
                            bool truncated, int attempt,
                            int max_attempts, int tls_error_code) {
  if (tlsOomDisposition(tls_error_code) ==
      TlsOomDisposition::kJobDefers)
    return false;
  return httpShouldRetry(error, status, truncated, attempt,
                         max_attempts);
}

// ------------------------------------------------------- TLS options
// Shared shape with ws_client.hpp (kept as separate types so each
// header stands alone; keep the fields in sync).
enum class HttpTlsVerify {
  kBuiltinBundle,     // core 4.0.0 Mozilla bundle (default, verified)
  kCustomBundle,      // caller-supplied esp_crt_bundle-format bundle
  kCustomPem,         // caller-supplied root CA PEM (setCACert)
  kInsecureExplicit,  // setInsecure(): NO verification, explicit opt-in
                      // only, never a fallback.
};

struct HttpTlsOptions {
  HttpTlsVerify verify = HttpTlsVerify::kBuiltinBundle;
  const uint8_t* bundle = nullptr;  // kCustomBundle only; must outlive use
  size_t bundle_size = 0;
  const char* ca_pem = nullptr;  // kCustomPem only; must outlive use
};

#if defined(ARDUINO)
// ------------------------------------------------------------ client
}  // namespace jpeq_fetch

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <esp_timer.h>

namespace jpeq_fetch {

struct HttpGetOptions {
  HttpTlsOptions tls;
  uint32_t connect_timeout_ms = 5000;   // Python default (connect 5 s)
  uint32_t read_timeout_ms = 15000;     // Python default (read 15 s);
                                        // idle timeout: no bytes at all
  // Overall bound across all redirect hops.  0 = derived:
  // (connect + read) * (max_redirects + 1).  Set explicitly for the R8
  // sweep (58 offices in 60 s) so one slow office cannot eat the cycle.
  uint32_t total_timeout_ms = 0;
  int max_redirects = kHttpDefaultMaxRedirects;
  size_t max_body_bytes = kHttpDefaultMaxBodyBytes;
  bool allow_http_downgrade = false;  // refuse https -> http redirects
  const char* user_agent = "JPEQLITE/0.1";
  const char* accept = "*/*";
  // Extra request header lines, each ending in \r\n, or nullptr.
  const char* extra_headers = nullptr;
};

struct HttpGetResult {
  int status = 0;          // 0 = no HTTP response received
  size_t body_bytes = 0;   // bytes delivered to the callback / string
  bool truncated = false;  // body exceeded max_body_bytes; treat as
                           // failure (inputs-spec sec. 10)
  int redirects_followed = 0;
  HttpGetError error = HttpGetError::kNone;
  int tls_error_code = 0;   // WiFiClientSecure::lastError on kConnect
  std::string tls_error;    // its message; empty when not a TLS failure
  int64_t elapsed_us = 0;
  std::string final_url;
  bool ok() const {
    return error == HttpGetError::kNone && status >= 200 && status < 300 &&
           !truncated;
  }
};

// Body sink: called with decoded body pieces (never more than
// max_body_bytes in total).  Return false to abort the transfer.
using HttpBodyCallback =
    std::function<bool(const uint8_t* data, size_t len)>;

namespace http_detail {

inline bool applyTlsOptions(WiFiClientSecure& client,
                            const HttpTlsOptions& tls) {
  // CloudFront-fronted JMA endpoints are HTTP/2-first; offer
  // HTTP/1.1 explicitly so the TLS handshake negotiates the
  // protocol this client speaks.  The array must outlive the
  // client (core requirement), hence static storage.
  static const char* kAlpnHttp11[] = {"http/1.1", nullptr};
  client.setAlpnProtocols(kAlpnHttp11);
  switch (tls.verify) {
    case HttpTlsVerify::kBuiltinBundle:
      client.useBuiltinCACertBundle();
      return true;
    case HttpTlsVerify::kCustomBundle:
      if (tls.bundle == nullptr || tls.bundle_size == 0) return false;
      client.setCACertBundle(tls.bundle, tls.bundle_size);
      return true;
    case HttpTlsVerify::kCustomPem:
      if (tls.ca_pem == nullptr) return false;
      client.setCACert(tls.ca_pem);
      return true;
    case HttpTlsVerify::kInsecureExplicit:
      client.setInsecure();  // only on explicit opt-in, never a fallback
      return true;
  }
  return false;
}

inline bool isRedirectStatus(int status) {
  return status == 301 || status == 302 || status == 303 ||
         status == 307 || status == 308;
}

}  // namespace http_detail

// Blocking HTTPS (or HTTP) GET with redirect following and a streaming
// body callback, over a reusable keep-alive session.
//
// Why reuse (measured 2026-12-13 on the spare unit): a fresh TLS
// handshake per fetch -- 58 R8 offices plus feeds/telegrams every
// 60 s -- churns mbedTLS internal-RAM buffers until the heap is
// fragmented (61 KiB free, 3.5 KiB max block) and every handshake
// fails.  Holding a session across the fetches to one host (the
// 58 R8 offices, a run of www.data.jma.go.jp feeds) allocates
// those buffers once and keeps them.  Only one host's session is
// held at a time, though: holding www.jma.go.jp and
// www.data.jma.go.jp together next to the EEW WebSocket starved
// the next handshake (PSA -141, 2026-12-15/16; see
// fetchSessionShouldClose above).  The sketch closes the other
// host's session before each TLS fetch.
// A session is reused only when the previous response framing was
// complete (chunked terminator or Content-Length satisfied) and the
// server did not send Connection: close; any error closes it, and a
// stale reused connection that fails before any response byte is
// retried once on a fresh connection.  Redirect bodies are discarded
// (not passed to the callback); the callback sees only the final
// response body.  Error statuses are returned, not retried (Python
// request_with_retry retries transport failures only, and that policy
// stays with the caller).  Runs in the caller's task; keep it out of
// the EEW receive task.  Not thread-safe: one caller at a time (the
// sketch serialises fetches with its TLS mutex).
class HttpSession {
 public:
  HttpSession() = default;
  HttpSession(const HttpSession&) = delete;
  HttpSession& operator=(const HttpSession&) = delete;
  ~HttpSession() { close(); }

  void close() {
    // Always stop() both clients, open or not: a FAILED
    // connect/handshake leaves open_ false, and skipping
    // stop() then leaks the mbedTLS context and its buffers
    // on every failed attempt -- the heap-starvation spiral
    // behind the 41-hour fetch outage (2026-12-22 audit).
    tls_client_.stop();
    plain_client_.stop();
    open_ = false;
    host_.clear();
  }

  bool isOpen() const { return open_; }
  uint32_t handshakes() const { return handshakes_; }
  uint32_t reuses() const { return reuses_; }

  // True when get(url) would reuse the held connection (no new TLS
  // handshake), so the caller need not free its handshake reserve.
  bool wouldReuse(const char* url, const HttpTlsOptions& tls) const {
    HttpUrlParts parts;
    if (!open_ || !parseHttpUrl(url, parts)) return false;
    return parts.tls == tls_ && parts.port == port_ &&
           parts.host == host_ && tls.ca_pem == ca_pem_ &&
           tls.verify == verify_;
  }

  HttpGetResult get(const char* url, const HttpBodyCallback& on_body,
                    const HttpGetOptions& options = HttpGetOptions()) {
    HttpGetResult result;
    const int64_t start_us = esp_timer_get_time();
    HttpUrlParts current;
    if (!parseHttpUrl(url, current)) {
      result.error = HttpGetError::kBadUrl;
      return result;
    }
    const uint32_t total_ms =
        options.total_timeout_ms != 0
            ? options.total_timeout_ms
            : (options.connect_timeout_ms + options.read_timeout_ms) *
                  static_cast<uint32_t>(options.max_redirects + 1);
    const int64_t deadline_us =
        start_us + static_cast<int64_t>(total_ms) * 1000;
    bool stale_retried = false;

    for (int hop = 0;; ++hop) {
      result.status = 0;  // until this hop produces a response head
      result.final_url = httpUrlToString(current);
      const bool reuse = open_ && current.tls == tls_ &&
                         current.port == port_ && current.host == host_ &&
                         options.tls.ca_pem == ca_pem_ &&
                         options.tls.verify == verify_ &&
                         client()->connected();
      if (!reuse) {
        close();
        if (current.tls) {
          if (!http_detail::applyTlsOptions(tls_client_, options.tls)) {
            result.error = HttpGetError::kTlsConfig;
            break;
          }
          // setHandshakeTimeout() takes seconds in core 4.0.0.
          tls_client_.setHandshakeTimeout(
              (options.connect_timeout_ms + 999) / 1000);
        }
        if (esp_timer_get_time() >= deadline_us) {
          result.error = HttpGetError::kTimeout;
          break;
        }
        const bool connected =
            current.tls
                ? tls_client_.connect(
                      current.host.c_str(), current.port,
                      static_cast<int32_t>(options.connect_timeout_ms)) != 0
                : plain_client_.connect(
                      current.host.c_str(), current.port,
                      static_cast<int32_t>(options.connect_timeout_ms)) != 0;
        if (!connected) {
          result.error = HttpGetError::kConnect;
          if (current.tls) {
            // Capture before close(): distinguishes a CA verify
            // failure from heap exhaustion (PSA -141) on device,
            // where error=3 alone cannot.
            char err[128] = "";
            result.tls_error_code =
                tls_client_.lastError(err, sizeof(err));
            result.tls_error = err;
          }
          close();
          break;
        }
        open_ = true;
        tls_ = current.tls;
        port_ = current.port;
        host_ = current.host;
        ca_pem_ = options.tls.ca_pem;
        verify_ = options.tls.verify;
        ++handshakes_;
      } else {
        ++reuses_;
      }
      Client* client = this->client();

      std::string req;
      req.reserve(384);
      req += "GET ";
      req += current.path;
      req += " HTTP/1.1\r\nHost: ";
      req += current.host;
      const uint16_t default_port = current.tls ? 443 : 80;
      if (current.port != default_port) {
        req += ':';
        req += std::to_string(current.port);
      }
      req += "\r\nUser-Agent: ";
      req += options.user_agent != nullptr ? options.user_agent
                                           : "JPEQLITE/0.1";
      req += "\r\nAccept: ";
      req += options.accept != nullptr ? options.accept : "*/*";
      // No gzip: identity only, so the body can stream into the
      // parsers.  Keep-alive: the session is held for the next GET
      // to this host (see class comment).
      req += "\r\nAccept-Encoding: identity\r\nConnection: keep-alive\r\n";
      if (options.extra_headers != nullptr) req += options.extra_headers;
      req += "\r\n";
      size_t hop_bytes_rx = 0;
      if (client->write(reinterpret_cast<const uint8_t*>(req.data()),
                        req.size()) != req.size()) {
        close();
        if (reuse && !stale_retried) {
          stale_retried = true;
          --hop;
          continue;
        }
        result.error = HttpGetError::kConnect;
        break;
      }

      // --- response head (bounded, idle + overall deadline) ---
      std::string buf;
      HttpResponseHead head;
      size_t head_len = 0;
      HttpParseResult pr = HttpParseResult::kNeedMore;
      int64_t last_rx_us = esp_timer_get_time();
      uint8_t chunk[2048];
      while (pr == HttpParseResult::kNeedMore) {
        const int64_t now = esp_timer_get_time();
        if (now >= deadline_us ||
            now - last_rx_us >
                static_cast<int64_t>(options.read_timeout_ms) * 1000) {
          result.error = HttpGetError::kTimeout;
          break;
        }
        const int avail = client->available();
        if (avail > 0) {
          size_t want = static_cast<size_t>(avail);
          if (want > sizeof(chunk)) want = sizeof(chunk);
          const int got = client->read(chunk, want);
          if (got <= 0) {
            result.error = HttpGetError::kProtocol;
            break;
          }
          hop_bytes_rx += static_cast<size_t>(got);
          last_rx_us = esp_timer_get_time();
          buf.append(reinterpret_cast<const char*>(chunk),
                     static_cast<size_t>(got));
          pr = parseHttpResponseHead(buf.data(), buf.size(), head,
                                     head_len);
        } else if (!client->connected()) {
          result.error = HttpGetError::kProtocol;  // closed before head
          break;
        } else {
          delay(1);
        }
      }
      if (result.error != HttpGetError::kNone || pr != HttpParseResult::kOk) {
        if (result.error == HttpGetError::kNone)
          result.error = HttpGetError::kProtocol;
        close();
        // Stale keep-alive (server idled it out between cycles):
        // nothing was received, so one fresh retry is safe.
        if (reuse && !stale_retried && hop_bytes_rx == 0 &&
            result.error != HttpGetError::kTimeout) {
          stale_retried = true;
          result.error = HttpGetError::kNone;
          --hop;
          continue;
        }
        break;
      }
      result.status = head.status;

      // --- redirect? ---
      if (http_detail::isRedirectStatus(head.status) &&
          !head.location.empty()) {
        // Redirect body framing is not drained; drop the session
        // unless the body is known-empty.
        const bool empty_body =
            head.content_length == 0 ||
            (head.status == 304) ||
            (head.status >= 100 && head.status < 200);
        if (!empty_body || head.connection_close) close();
        if (hop >= options.max_redirects) {
          result.error = HttpGetError::kTooManyRedirects;
          break;
        }
        HttpUrlParts next;
        if (!resolveHttpRedirect(current, head.location, next)) {
          result.error = HttpGetError::kProtocol;
          break;
        }
        if (current.tls && !next.tls && !options.allow_http_downgrade) {
          result.error = HttpGetError::kDowngradeRefused;
          break;
        }
        current = next;
        ++result.redirects_followed;
        continue;
      }

      // --- body ---
      const bool no_body = head.status == 204 || head.status == 304 ||
                           (head.status >= 100 && head.status < 200);
      size_t delivered = 0;
      bool aborted = false;
      bool framing_complete = no_body;
      auto deliver = [&](const uint8_t* data, size_t len) -> bool {
        if (len == 0) return true;
        if (delivered + len > options.max_body_bytes) {
          const size_t take = options.max_body_bytes - delivered;
          if (take > 0 && on_body && !on_body(data, take)) {
            aborted = true;
            return false;
          }
          delivered += take;
          result.truncated = true;
          return false;  // stop reading; oversize is a failure upstream
        }
        if (on_body && !on_body(data, len)) {
          aborted = true;
          return false;
        }
        delivered += len;
        return true;
      };

      std::string pending = buf.substr(head_len);  // body already read
      buf.clear();
      if (!no_body && head.chunked) {
        ChunkedDecoder decoder(options.max_body_bytes);
        std::string decoded;
        bool done = false;
        bool failed = false;
        while (!done && !failed) {
          if (!pending.empty()) {
            decoded.clear();
            const ChunkedDecoder::Result dr = decoder.feed(
                reinterpret_cast<const uint8_t*>(pending.data()),
                pending.size(), decoded);
            pending.clear();
            if (!decoded.empty() &&
                !deliver(reinterpret_cast<const uint8_t*>(decoded.data()),
                         decoded.size())) {
              failed = true;
              break;
            }
            if (decoder.truncated()) result.truncated = true;
            if (dr == ChunkedDecoder::Result::kDone) done = true;
            if (dr == ChunkedDecoder::Result::kError) {
              result.error = HttpGetError::kProtocol;
              failed = true;
            }
            if (result.truncated) break;  // stop early, see deliver()
            continue;
          }
          const int64_t now = esp_timer_get_time();
          if (now >= deadline_us ||
              now - last_rx_us >
                  static_cast<int64_t>(options.read_timeout_ms) * 1000) {
            result.error = HttpGetError::kTimeout;
            break;
          }
          const int avail = client->available();
          if (avail > 0) {
            size_t want = static_cast<size_t>(avail);
            if (want > sizeof(chunk)) want = sizeof(chunk);
            const int got = client->read(chunk, want);
            if (got <= 0) {
              result.error = HttpGetError::kProtocol;
              break;
            }
            last_rx_us = esp_timer_get_time();
            pending.assign(reinterpret_cast<const char*>(chunk),
                           static_cast<size_t>(got));
          } else if (!client->connected()) {
            result.error = HttpGetError::kProtocol;  // EOF in chunked
            break;
          } else {
            delay(1);
          }
        }
        framing_complete = done && !result.truncated;
      } else if (!no_body) {
        int64_t remaining = head.content_length;  // -1: until close
        for (;;) {
          if (!pending.empty()) {
            size_t take = pending.size();
            if (remaining >= 0 && take > static_cast<size_t>(remaining)) {
              take = static_cast<size_t>(remaining);
            }
            const bool keep_going = deliver(
                reinterpret_cast<const uint8_t*>(pending.data()), take);
            if (remaining >= 0) remaining -= static_cast<int64_t>(take);
            pending.clear();
            if (!keep_going) break;
            if (remaining == 0) break;
            continue;
          }
          if (remaining == 0) break;
          const int64_t now = esp_timer_get_time();
          if (now >= deadline_us ||
              now - last_rx_us >
                  static_cast<int64_t>(options.read_timeout_ms) * 1000) {
            result.error = HttpGetError::kTimeout;
            break;
          }
          const int avail = client->available();
          if (avail > 0) {
            size_t want = static_cast<size_t>(avail);
            if (want > sizeof(chunk)) want = sizeof(chunk);
            const int got = client->read(chunk, want);
            if (got <= 0) {
              if (remaining > 0) result.error = HttpGetError::kProtocol;
              break;
            }
            last_rx_us = esp_timer_get_time();
            pending.assign(reinterpret_cast<const char*>(chunk),
                           static_cast<size_t>(got));
          } else if (!client->connected()) {
            if (remaining > 0) result.error = HttpGetError::kProtocol;
            break;  // clean EOF (length met or close-delimited)
          } else {
            delay(1);
          }
        }
        // Close-delimited bodies (no Content-Length) cannot be
        // reused: the end of body is the end of connection.
        framing_complete = head.content_length >= 0 && remaining == 0 &&
                           !result.truncated;
      }
      result.body_bytes = delivered;
      if (aborted && result.error == HttpGetError::kNone) {
        result.error = HttpGetError::kAbortedByCallback;
      }
      if (!framing_complete || head.connection_close ||
          result.error != HttpGetError::kNone) {
        close();
      }
      break;
    }

    result.elapsed_us = esp_timer_get_time() - start_us;
    return result;
  }

 private:
  Client* client() {
    return tls_ ? static_cast<Client*>(&tls_client_)
                : static_cast<Client*>(&plain_client_);
  }
  const Client* client() const {
    return tls_ ? static_cast<const Client*>(&tls_client_)
                : static_cast<const Client*>(&plain_client_);
  }

  WiFiClientSecure tls_client_;
  WiFiClient plain_client_;
  bool open_ = false;
  bool tls_ = true;
  uint16_t port_ = 443;
  std::string host_;
  const char* ca_pem_ = nullptr;
  HttpTlsVerify verify_ = HttpTlsVerify::kBuiltinBundle;
  uint32_t handshakes_ = 0;
  uint32_t reuses_ = 0;
};

// One-shot GET on a temporary session (connection closed on return).
inline HttpGetResult httpGet(const char* url,
                             const HttpBodyCallback& on_body,
                             const HttpGetOptions& options =
                                 HttpGetOptions()) {
  HttpSession session;
  return session.get(url, on_body, options);
}

// Convenience wrapper collecting the body into a capped string.
// On truncation the partial body is kept and result.truncated is set;
// callers must treat that as failure (inputs-spec sec. 10).
inline HttpGetResult httpGetString(
    const char* url, std::string& body_out,
    const HttpGetOptions& options = HttpGetOptions()) {
  body_out.clear();
  body_out.reserve(options.max_body_bytes < 65536
                       ? options.max_body_bytes
                       : 65536);
  return httpGet(
      url,
      [&body_out](const uint8_t* data, size_t len) {
        body_out.append(reinterpret_cast<const char*>(data), len);
        return true;
      },
      options);
}

}  // namespace jpeq_fetch
#else
}  // namespace jpeq_fetch
#endif  // ARDUINO

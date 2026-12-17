// log_http.hpp -- direct HTTP export of a rotated log generation
// to the old JPEQ PC (2026-12-17, YNGMT).
//
// The unit keeps two log generations on LittleFS.  The generation
// that rotation would discard is parked in
// /log/mail_pending.log, snapshotted to /log/export_pending.log
// by housekeep (src/log/log_store.hpp), and exported from there.
// Primary route: one plain-HTTP POST per chunk to the receiver
// script on the old JPEQ PC (log-receiver/jpeqlite_log_receiver.py
// in this tree), which stores the chunk verbatim under its
// JPEQLITE folder, separate from the Python JPEQ folder.  The
// snapshot is trimmed only after a 2xx answer, so an unreachable
// PC loses nothing: the chunk stays pending and is retried with
// backoff.  The receiver deduplicates by content hash, so a
// retry after a lost answer does not store the chunk twice.
//
// Mail attachment (the earlier route) remains as the fallback
// only when HTTP is unconfigured, or when HTTP has been failing
// for a full day, or when pending bytes pass the pressure bound
// below (LittleFS is shared with the dictionaries; an export
// backlog must not be allowed to eat it).  A chunk sent by mail
// is not also sent to the PC afterwards; that is the accepted
// cost of the pressure valve, and it is logged when it happens.
//
// Settings come from send_config.h (JPEQLITE_LOG_HTTP_*); the
// host is empty by default, which disables HTTP and keeps the
// previous mail-only behaviour.  The optional token is a
// credential: it lives in send_config.h only, is sent as a
// header, and is never logged.  Plain HTTP is for the home LAN
// only; do not point this at an internet host.
//
// Request building, response-status parsing, chunk sizing,
// retry backoff and the transport choice are pure C++17 and
// host-tested (firmware/config_log_test.cpp).  The socket part
// is compiled only under ARDUINO and runs in mail_task (PSRAM
// stack, no flash access, no TLS context, so it never competes
// with the fetch TLS budget).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace jpeq_lite {
namespace log_http {

struct LogHttpConfig {
  const char* host = "";       // empty = HTTP export disabled
  uint16_t port = 8765;
  const char* path = "/jpeqlite/log";
  const char* token = "";      // optional shared token (secret)
};

// One POST body: a whole discarded generation (64 KiB default
// cap, 128 KiB maximum) normally fits in a single chunk.
inline constexpr std::size_t kHttpChunkMaxBytes = 128 * 1024;
// Mail fallback chunk: the categorized attachments built from it
// are capped per mail by log_store::kLogMailMaxAttachment.
inline constexpr std::size_t kMailChunkMaxBytes = 512 * 1024;
// Mail fallback triggers (HTTP configured and failing): a full
// day of failures, or this much pending data.  512 KiB is two
// full generations at the maximum log cap plus the snapshot;
// beyond it the backlog, not the PC, is the problem.
inline constexpr uint64_t kMailFallbackFailAgeMs =
    24ull * 60 * 60 * 1000;
inline constexpr std::size_t kMailFallbackPendingBytes =
    512 * 1024;

namespace detail {
inline bool hasBadChars(const char* s, bool allow_slash) {
  if (s == nullptr) return true;
  for (const char* p = s; *p != '\0'; ++p) {
    unsigned char c = static_cast<unsigned char>(*p);
    if (c <= 0x20 || c == 0x7f) return true;
    if (!allow_slash && c == '/') return true;
  }
  return false;
}
}  // namespace detail

// True when HTTP export can be attempted.  The character checks
// keep a mistyped config value from breaking the request head
// (header injection through CR/LF in host/path/token).
inline bool configured(const LogHttpConfig& cfg) {
  if (cfg.host == nullptr || cfg.host[0] == '\0') return false;
  if (cfg.port == 0) return false;
  if (cfg.path == nullptr || cfg.path[0] != '/') return false;
  if (detail::hasBadChars(cfg.host, false)) return false;
  if (detail::hasBadChars(cfg.path, true)) return false;
  if (cfg.token != nullptr && cfg.token[0] != '\0' &&
      detail::hasBadChars(cfg.token, true))
    return false;
  return true;
}

// Filename the receiver will accept: one path component, log
// extension, no traversal.  The receiver enforces the same rule;
// checking here keeps a bad name from being retried forever.
// log_store::logAttachmentFilename output always passes.
inline bool validLogFilename(const std::string& name) {
  if (name.size() < 5 || name.size() > 128) return false;
  if (name.compare(name.size() - 4, 4, ".log") != 0) return false;
  if (name.find("..") != std::string::npos) return false;
  for (char c : name) {
    bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '.' || c == '-' ||
              c == '_';
    if (!ok) return false;
  }
  char first = name[0];
  return (first >= 'a' && first <= 'z') ||
         (first >= 'A' && first <= 'Z') ||
         (first >= '0' && first <= '9');
}

// Request head for one chunk POST.  The body itself is the raw
// log text, chronological, exactly as stored on the unit.
inline std::string buildRequestHead(const LogHttpConfig& cfg,
                                    const std::string& filename,
                                    std::size_t body_bytes) {
  std::string head = "POST ";
  head += cfg.path;
  head += " HTTP/1.1\r\nHost: ";
  head += cfg.host;
  if (cfg.port != 80) {
    head += ':';
    head += std::to_string(cfg.port);
  }
  head += "\r\nContent-Type: text/plain; charset=utf-8\r\n";
  head += "Content-Length: ";
  head += std::to_string(body_bytes);
  head += "\r\nX-JPEQLITE-Filename: ";
  head += filename;
  head += "\r\n";
  if (cfg.token != nullptr && cfg.token[0] != '\0') {
    head += "X-JPEQLITE-Token: ";
    head += cfg.token;
    head += "\r\n";
  }
  head += "Connection: close\r\n\r\n";
  return head;
}

// Status code from a response head, or -1 when the head is not
// an HTTP response.  Only the status line is read; the receiver
// answers a small JSON body the unit does not need.
inline int parseResponseStatus(const std::string& head) {
  if (head.compare(0, 5, "HTTP/") != 0) return -1;
  std::size_t sp = head.find(' ');
  if (sp == std::string::npos || sp + 4 > head.size()) return -1;
  int status = 0;
  for (std::size_t i = sp + 1; i < sp + 4; ++i) {
    if (head[i] < '0' || head[i] > '9') return -1;
    status = status * 10 + (head[i] - '0');
  }
  return status;
}

inline bool isSuccessStatus(int status) {
  return status >= 200 && status < 300;
}

// Bytes of `text` to export in one chunk: all of it when it
// fits, otherwise up to the last newline inside the cap, so a
// chunk never splits a log line.  Log lines are capped at
// log_store::kMaxLineBytes, far below either chunk cap, so the
// no-newline case (return the cap itself) is unreachable via
// formatLine; the rule keeps the function total.
inline std::size_t chunkBytes(const std::string& text,
                              std::size_t max_bytes) {
  if (text.size() <= max_bytes) return text.size();
  std::size_t nl = text.rfind('\n', max_bytes - 1);
  if (nl == std::string::npos) return max_bytes;
  return nl + 1;
}

// Retry spacing after the n-th consecutive HTTP failure
// (n >= 1): 1 min, 5 min, then 10 min.  The PC being off
// overnight must not become a connection attempt every cycle.
inline uint64_t retryDelayMs(uint32_t fail_count) {
  if (fail_count <= 1) return 60ull * 1000;
  if (fail_count == 2) return 5ull * 60 * 1000;
  return 10ull * 60 * 1000;
}

enum class Transport { kNone, kHttp, kMail };

// Which route the next pending chunk takes.  http_fail_age_ms
// is how long HTTP has been failing continuously (0 = it has
// not failed since the last success or boot); pending_bytes is
// snapshot + not-yet-snapshotted pending.  Mail takes over only
// on the fallback triggers above; with HTTP unconfigured the
// previous mail-only behaviour is preserved exactly, and with
// neither configured the chunk simply stays pending.
inline Transport chooseTransport(bool http_configured,
                                 bool mail_configured,
                                 uint64_t http_fail_age_ms,
                                 std::size_t pending_bytes) {
  if (http_configured && mail_configured &&
      http_fail_age_ms > 0 &&
      (http_fail_age_ms >= kMailFallbackFailAgeMs ||
       pending_bytes > kMailFallbackPendingBytes)) {
    return Transport::kMail;
  }
  if (http_configured) return Transport::kHttp;
  if (mail_configured) return Transport::kMail;
  return Transport::kNone;
}

}  // namespace log_http
}  // namespace jpeq_lite

// ---- socket part (Arduino only) -----------------------------------------
#ifdef ARDUINO
#include <WiFi.h>

namespace jpeq_lite {
namespace log_http {

// POST one chunk.  Returns true on a 2xx answer; status_out
// receives the HTTP status, or 0 when no answer arrived
// (connect/write/read failure).  Bounded: 5 s connect, 15 s
// overall for write + answer head, head capped at 4 KiB.
// Runs in mail_task; touches no flash.
inline bool postLog(const LogHttpConfig& cfg,
                    const std::string& filename,
                    const std::string& body, int& status_out) {
  status_out = 0;
  if (!configured(cfg) || !validLogFilename(filename) ||
      body.empty()) {
    return false;
  }
  WiFiClient client;
  if (!client.connect(cfg.host, cfg.port, 5000)) return false;
  const uint64_t deadline = millis() + 15000;
  std::string head = buildRequestHead(cfg, filename, body.size());
  auto write_all = [&](const char* data, std::size_t len) {
    std::size_t sent = 0;
    while (sent < len) {
      if (millis() > deadline) return false;
      std::size_t n = client.write(
          reinterpret_cast<const uint8_t*>(data + sent),
          len - sent);
      if (n == 0) {
        if (!client.connected()) return false;
        delay(10);
        continue;
      }
      sent += n;
    }
    return true;
  };
  if (!write_all(head.data(), head.size()) ||
      !write_all(body.data(), body.size())) {
    client.stop();
    return false;
  }
  std::string resp;
  while (millis() <= deadline && resp.size() <= 4096) {
    while (client.available() > 0 && resp.size() <= 4096) {
      int c = client.read();
      if (c < 0) break;
      resp += static_cast<char>(c);
      if (resp.size() >= 4 &&
          resp.compare(resp.size() - 4, 4, "\r\n\r\n") == 0) {
        status_out = parseResponseStatus(resp);
        client.stop();
        return isSuccessStatus(status_out);
      }
    }
    if (!client.connected() && client.available() == 0) break;
    delay(10);
  }
  status_out = parseResponseStatus(resp);
  client.stop();
  return isSuccessStatus(status_out);
}

}  // namespace log_http
}  // namespace jpeq_lite
#endif  // ARDUINO

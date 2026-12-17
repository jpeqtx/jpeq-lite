// Transport interfaces for JPEQ Lite Stage C inputs.
// Parsing/state logic in this directory has no Arduino/ESP-IDF dependency;
// the ESP32S3 firmware supplies concrete implementations of these interfaces
// (TLS WebSocket / HTTPS) behind them. No credentials live in this code:
// Wi-Fi settings come from wifi_config.h (WIFI_SSID / WIFI_PASS) in the
// sketch folder, and service secrets (Discord webhook, MQTT) are injected
// by the firmware's own config header placeholders, never hard-coded here.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace jpeq_lite {

// Monotonic-ish clock in epoch seconds (tests inject a fake).
struct IClock {
  virtual ~IClock() = default;
  virtual int64_t nowEpochSec() const = 0;
};

// One inbound text frame (WebSocket message). Implementations must cap the
// frame size before handing it to a parser; parsers also enforce their own
// input cap and reject oversize input without partial state changes.
struct ITextFrameSink {
  virtual ~ITextFrameSink() = default;
  virtual void onTextFrame(const std::string& sourceId, const std::string& frame) = 0;
  virtual void onDisconnected(const std::string& sourceId) = 0;
};

struct HttpResult {
  int status = 0;          // 0 = transport failure (no HTTP response)
  std::string body;        // capped by the implementation (see spec memory bounds)
  bool truncated = false;  // body hit the cap; callers must treat as failure
};

// Blocking HTTPS GET with connect/read timeouts in milliseconds.
// Python reference: request_with_retry (jpeq_tx_yakitama_40.py:54) retries
// only transport exceptions, never HTTP error statuses, with backoff
// 1s * 2^attempt. Implementations should mirror that.
struct IHttpClient {
  virtual ~IHttpClient() = default;
  virtual HttpResult get(const std::string& url, int connectTimeoutMs,
                         int readTimeoutMs) = 0;
};

}  // namespace jpeq_lite

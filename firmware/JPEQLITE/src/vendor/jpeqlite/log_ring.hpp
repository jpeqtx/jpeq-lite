// Fixed-capacity log ring buffer. Portable C++17, no allocation after
// construction, so it can live in internal RAM or PSRAM on device.
//
// Missing material stays visible: every entry carries a sequence number
// and the ring counts how many entries were overwritten, so a reader can
// always tell that (and how much) history is gone instead of mistaking a
// truncated log for a quiet device.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace jpeqlite {

enum class LogLevel : uint8_t { kDebug = 0, kInfo = 1, kWarn = 2, kError = 3 };

struct LogEntry {
  uint32_t seq = 0;
  uint32_t t_ms = 0;       // monotonic ms since boot (wraps; seq orders)
  LogLevel level = LogLevel::kInfo;
  uint16_t code = 0;       // stable event code, see design doc table
  char msg[64] = {};       // truncated visibly with '>' as last char
};

template <size_t Capacity>
class LogRing {
 public:
  static_assert(Capacity >= 8, "ring too small to be useful");

  void push(uint32_t t_ms, LogLevel level, uint16_t code, const char* msg) {
    LogEntry& e = entries_[head_];
    e.seq = next_seq_++;
    e.t_ms = t_ms;
    e.level = level;
    e.code = code;
    copy_msg(e.msg, msg);
    head_ = (head_ + 1) % Capacity;
    if (count_ < Capacity) {
      ++count_;
    } else {
      ++dropped_;
    }
  }

  size_t size() const { return count_; }
  uint32_t dropped() const { return dropped_; }
  uint32_t next_seq() const { return next_seq_; }
  uint32_t oldest_seq() const {
    return count_ == 0 ? next_seq_ : next_seq_ - static_cast<uint32_t>(count_);
  }

  // Visits entries with seq >= since_seq, oldest first. Returns how many
  // entries in [since_seq, oldest_seq) were already overwritten, i.e. the
  // size of the visible gap the reader must be told about.
  template <typename Fn>
  uint32_t for_each_since(uint32_t since_seq, Fn&& fn) const {
    uint32_t gap = 0;
    if (since_seq < oldest_seq()) gap = oldest_seq() - since_seq;
    size_t start = (head_ + Capacity - count_) % Capacity;
    for (size_t i = 0; i < count_; ++i) {
      const LogEntry& e = entries_[(start + i) % Capacity];
      if (e.seq >= since_seq) fn(e);
    }
    return gap;
  }

 private:
  static void copy_msg(char (&dst)[64], const char* src) {
    if (src == nullptr) src = "";
    size_t n = std::strlen(src);
    if (n < sizeof(dst)) {
      std::memcpy(dst, src, n + 1);
    } else {
      std::memcpy(dst, src, sizeof(dst) - 2);
      dst[sizeof(dst) - 2] = '>';  // visible truncation marker
      dst[sizeof(dst) - 1] = '\0';
    }
  }

  LogEntry entries_[Capacity];
  size_t head_ = 0;
  size_t count_ = 0;
  uint32_t next_seq_ = 1;
  uint32_t dropped_ = 0;
};

}  // namespace jpeqlite

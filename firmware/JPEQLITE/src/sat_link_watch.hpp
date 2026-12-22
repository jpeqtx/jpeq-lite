// sat_link_watch.hpp -- satellite UART link supervision (2026-12-17).
//
// Why this exists: after the 2026-12-17 10:17 JST rollback flash,
// Lite received zero satellite frames until 10:23:48 and logged
// nothing about it.  The SPRESENSE side sends only $QZQSM
// sentences (no boot banner, no heartbeat on Serial2 in
// DcReportMonitorAllUart), and the Lite side never checked how
// long the satellite input had been silent, never wrote to the
// SPRESENSE (GPIO43 TX was configured but unused), and never
// re-initialised Serial1.  A dead receiver and a quiet sky were
// indistinguishable in the log.
//
// This header is the pure, host-testable part:
//   SatLineAssembler -- byte stream -> lines, garbage tolerant
//   SatSilenceWatch  -- decides when silence is abnormal and
//                       what to do (log / re-request / UART reset)
// The sketch wires them to Serial1 and log_line.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace jpeqlite_sat {

// ----------------------------------------------------------------
// Line assembly for the SPRESENSE UART.
//
// Defects of the previous inline code (JPEQLITE.ino sat_rx_task):
//   * NUL / control bytes were stored in the line buffer, so a
//     garbage byte at a power transition produced a "len=0"
//     rejected line (observed 2026-12-17 10:23:45, 3 s before
//     frames resumed) and truncated the real line at strlen().
//   * An overlong line reset the length to 0 mid-line, so the
//     tail of the garbage was parsed as a fresh line.
// Here: bytes outside printable ASCII (except CR/LF) are counted
// as garbage and dropped; an overlong line is discarded whole,
// up to and including its newline.
class SatLineAssembler {
 public:
  static constexpr size_t kCapacity = 192;

  // Feed one byte.  Returns true when a complete non-empty line
  // is ready in line() (NUL-terminated, CR/LF stripped).
  bool feed(int c) {
    if (c == '\n' || c == '\r') {
      if (discarding_) {
        discarding_ = false;
        len_ = 0;
        return false;
      }
      if (len_ == 0) return false;  // blank line: not a line
      buf_[len_] = '\0';
      ready_len_ = len_;
      len_ = 0;
      return true;
    }
    if (discarding_) return false;
    if (c < 0x20 || c >= 0x7F) {
      ++garbage_bytes_;
      return false;
    }
    if (len_ >= kCapacity - 1) {
      // Overlong: drop the whole line, resync at its newline.
      discarding_ = true;
      len_ = 0;
      ++overlong_lines_;
      return false;
    }
    buf_[len_++] = static_cast<char>(c);
    return false;
  }

  const char* line() const { return buf_; }
  size_t line_len() const { return ready_len_; }
  uint32_t garbage_bytes() const { return garbage_bytes_; }
  uint32_t overlong_lines() const { return overlong_lines_; }

 private:
  char buf_[kCapacity] = {};
  size_t len_ = 0;
  size_t ready_len_ = 0;
  bool discarding_ = false;
  uint32_t garbage_bytes_ = 0;
  uint32_t overlong_lines_ = 0;
};

// ----------------------------------------------------------------
// Silence supervision.
//
// Steady state evidence (2026-12-17 logs): an accepted MT43/MT44
// frame every ~2 s while tracking (15 frames per ~30 s), and
// MT63 null frames every ~4 s at worst.  30 s without any
// accepted frame is therefore abnormal, not a quiet sky.
//
// Actions, in escalating order, each rate-limited so the log
// stays readable:
//   kLogSilence  -- first crossing, then once per repeat period
//   kReRequest   -- write "status\n" to the SPRESENSE (its
//                   Serial2 RX); a live receiver answers with a
//                   ">> [spresense] alive ..." line
//   kResetUart   -- silence past the reset threshold: end/begin
//                   Serial1 in case the local UART wedged
// Any accepted frame (MT43/MT44/MT63) or SPRESENSE housekeeping
// line clears the silence and re-arms every action.
class SatSilenceWatch {
 public:
  struct Config {
    uint32_t silence_ms = 30000;       // abnormal-silence threshold
    uint32_t repeat_ms = 60000;        // log + re-request period
    uint32_t uart_reset_ms = 120000;   // UART re-init threshold
    uint32_t uart_reset_repeat_ms = 120000;
  };

  enum Action : uint32_t {
    kNone = 0,
    kLogSilence = 1u << 0,
    kReRequest = 1u << 1,
    kResetUart = 1u << 2,
  };

  SatSilenceWatch() : cfg_(Config{}) {}
  explicit SatSilenceWatch(Config cfg) : cfg_(cfg) {}

  // Call once when the UART starts listening: silence is measured
  // from here until the first frame, so a receiver that never
  // comes up is reported too (the 2026-12-17 case).
  void begin(uint32_t now_ms) {
    started_ = true;
    last_frame_ms_ = now_ms;
    last_uart_byte_ms_ = now_ms;
    have_frame_ = false;
    reset_actions();
  }

  // Any byte arrived on the UART (valid or not).
  void on_uart_byte(uint32_t now_ms) { last_uart_byte_ms_ = now_ms; }

  // An accepted satellite frame (any MT, MT63 included) arrived.
  // Only this clears the silence: a SPRESENSE housekeeping line
  // proves the receiver CPU is alive but must NOT clear it, or a
  // receiver that never acquires would reset the watch every
  // 60 s heartbeat and never be reported.
  void on_frame(uint32_t now_ms) {
    last_frame_ms_ = now_ms;
    last_uart_byte_ms_ = now_ms;
    have_frame_ = true;
    reset_actions();
  }

  // A SPRESENSE housekeeping line arrived (boot / heartbeat /
  // status answer): recorded for the silence log, does not
  // clear the frame silence.
  void on_housekeeping(uint32_t now_ms) {
    last_housekeeping_ms_ = now_ms;
    last_uart_byte_ms_ = now_ms;
    have_housekeeping_ = true;
  }

  // Poll (the RX task loops every few ms).  Returns the actions
  // to perform now; each action is returned at most once per its
  // repeat period while the silence continues.
  uint32_t poll(uint32_t now_ms) {
    if (!started_) return kNone;
    uint32_t age = now_ms - last_frame_ms_;  // wrap-safe
    if (age < cfg_.silence_ms) return kNone;
    uint32_t actions = kNone;
    if (!logged_ || now_ms - last_log_ms_ >= cfg_.repeat_ms) {
      actions |= kLogSilence | kReRequest;
      logged_ = true;
      last_log_ms_ = now_ms;
    }
    if (age >= cfg_.uart_reset_ms &&
        (!uart_reset_done_ ||
         now_ms - last_uart_reset_ms_ >= cfg_.uart_reset_repeat_ms)) {
      actions |= kResetUart;
      uart_reset_done_ = true;
      last_uart_reset_ms_ = now_ms;
    }
    return actions;
  }

  bool have_frame() const { return have_frame_; }
  uint32_t frame_age_ms(uint32_t now_ms) const {
    return started_ ? now_ms - last_frame_ms_ : 0;
  }
  uint32_t uart_age_ms(uint32_t now_ms) const {
    return started_ ? now_ms - last_uart_byte_ms_ : 0;
  }
  bool have_housekeeping() const { return have_housekeeping_; }
  uint32_t housekeeping_age_ms(uint32_t now_ms) const {
    return have_housekeeping_ ? now_ms - last_housekeeping_ms_ : 0;
  }

 private:
  void reset_actions() {
    logged_ = false;
    uart_reset_done_ = false;
    last_log_ms_ = 0;
    last_uart_reset_ms_ = 0;
  }

  Config cfg_;
  bool started_ = false;
  bool have_frame_ = false;
  uint32_t last_frame_ms_ = 0;
  uint32_t last_uart_byte_ms_ = 0;
  bool have_housekeeping_ = false;
  uint32_t last_housekeeping_ms_ = 0;
  bool logged_ = false;
  uint32_t last_log_ms_ = 0;
  bool uart_reset_done_ = false;
  uint32_t last_uart_reset_ms_ = 0;
};

// SPRESENSE housekeeping lines (boot banner / alive heartbeat /
// status answer) start with this prefix.  They prove the receiver
// CPU and UART are alive even before GNSS acquisition, which is
// exactly what was invisible on 2026-12-17.
inline bool is_spresense_housekeeping(const char* line) {
  static const char kPrefix[] = ">> [spresense]";
  return line != nullptr &&
         std::strncmp(line, kPrefix, sizeof(kPrefix) - 1) == 0;
}

// UART line mixing (2026-12-22 audit): a housekeeping line and
// a $QZQSM frame have been observed spliced into one received
// line (the frame embedded after housekeeping text), and the
// whole line was rejected, losing the satellite frame.  The
// SPRESENSE writes housekeeping and frames from different
// contexts on one UART, so the receiver must resynchronise:
// find an embedded "$QZQSM,<svid>,<63hex>*<2hex>" sentence
// anywhere in the line and hand back exactly that sentence
// (checksum validation stays with dcr::parseLine).  Returns
// the sentence length written to `out` (NUL-terminated), or 0
// when no complete-looking sentence is present.  A sentence
// at the very start is the caller's normal path; this is for
// the mixed case, but accepting it here too is harmless.
inline size_t extract_qzqsm_sentence(const char* line, char* out,
                                     size_t out_cap) {
  if (line == nullptr || out == nullptr || out_cap == 0) return 0;
  const char* p = std::strstr(line, "$QZQSM,");
  if (p == nullptr) return 0;
  // Sentence shape: $QZQSM, + svid digits + ',' + 63 hex + '*'
  // + 2 hex.  Scan it strictly so housekeeping text that merely
  // mentions $QZQSM is not rescued as a frame.
  const char* q = p + 7;  // past "$QZQSM,"
  const char* svid_begin = q;
  while (*q >= '0' && *q <= '9') ++q;
  if (q == svid_begin || q - svid_begin > 4 || *q != ',')
    return 0;
  ++q;
  for (int i = 0; i < 63; ++i, ++q) {
    const char c = *q;
    const bool hex = (c >= '0' && c <= '9') ||
                     (c >= 'A' && c <= 'F') ||
                     (c >= 'a' && c <= 'f');
    if (!hex) return 0;
  }
  if (*q != '*') return 0;
  ++q;
  for (int i = 0; i < 2; ++i, ++q) {
    const char c = *q;
    const bool hex = (c >= '0' && c <= '9') ||
                     (c >= 'A' && c <= 'F') ||
                     (c >= 'a' && c <= 'f');
    if (!hex) return 0;
  }
  const size_t len = static_cast<size_t>(q - p);
  if (len + 1 > out_cap) return 0;
  std::memcpy(out, p, len);
  out[len] = '\0';
  return len;
}

// A housekeeping fragment spliced into another line (or with
// its head eaten by mixing) still proves the receiver CPU and
// UART are alive: any line containing the housekeeping marker
// or an "alive" heartbeat token counts, not only a clean
// prefix.  Frame sentences are extracted first by the caller,
// so this never swallows a $QZQSM frame.
inline bool contains_housekeeping_fragment(const char* line) {
  if (line == nullptr) return false;
  if (std::strstr(line, "[spresense]") != nullptr) return true;
  // Heartbeat tokens: "alive why=..." plus the numbered
  // continuation lines alive2..alive10 (alive10 added by
  // DcReportMonitorAllUart.ino v1.8).  A fragment whose head
  // was eaten by line mixing may start mid-token, so accept
  // "alive" followed by a digit, or by " why=" / a space at
  // a word boundary -- not "alive" inside other words.
  for (const char* p = line; (p = std::strstr(p, "alive")) != nullptr;
       ++p) {
    const bool boundary =
        p == line || p[-1] == ' ' || p[-1] == ']' || p[-1] == '>';
    if (!boundary) continue;
    const char next = p[5];
    if (next >= '0' && next <= '9') return true;
    if (std::strncmp(p, "alive why=", 10) == 0) return true;
    if (next == ' ' && std::strstr(p, "fage=") != nullptr)
      return true;
  }
  return false;
}

// Rate limiter for repetitive satellite log lines (rejected
// lines, housekeeping): first occurrence logs, then at most
// once per period, carrying the suppressed count so nothing
// is silently lost from the record (2026-12-22 audit).
class SatLogGate {
 public:
  explicit SatLogGate(uint32_t period_ms = 60000)
      : period_ms_(period_ms) {}
  // True when this occurrence should be logged now.
  // suppressed() then reports how many were held back since
  // the previous logged line.
  bool should_log(uint32_t now_ms) {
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
  uint32_t suppressed() const { return last_suppressed_; }

 private:
  uint32_t period_ms_;
  bool started_ = false;
  uint32_t last_log_ms_ = 0;
  uint32_t suppressed_ = 0;
  uint32_t last_suppressed_ = 0;
};

}  // namespace jpeqlite_sat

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
  // continuation lines alive2..alive12 (alive10 added by
  // DcReportMonitorAllUart.ino v1.8, alive11/alive12 by v1.9).  A fragment whose head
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

// ----------------------------------------------------------------
// Receiver state separation (2026-12-25, 0.2.19): "the receiver
// itself is not detected" and "the receiver is detected but no
// satellite is visible" were the same silence in the log.  The
// SPRESENSE heartbeat already carries gnss=on/err, the tracked
// L1S count and the selection mask (selm: bit0 GPS, bit1
// QZ_L1CA, bit2 QZ_L1S); parse those fields instead of
// discarding them, and classify from frame age + heartbeat age.
struct ReceiverFields {
  int gnss_started = -1;  // -1 unknown, 0 err, 1 on
  int l1s_tracked = -1;   // -1 unknown, else tracked L1S count
  int sat_tracked = -1;
  int sel_mask = -1;
  // SPRESENSE v1.9 alive11/alive12 (2026-12-27): signal/tracking
  // breakdown so a reception blank can be told apart as signal
  // shortage vs tracking selection.  -1 = not yet received.
  int gps_count = -1;
  int l1ca_count = -1;
  int oth_count = -1;
  int used_count = -1;
  int cn_max_dbhz = -1;
  int cn_mean_dbhz = -1;
  // alive12 lists, kept verbatim (fixed-size, no allocation):
  // "61:42,62:35" or "none"; empty until first alive12.
  char l1s_el[64] = "";
  char l1ca_cn[96] = "";
};

// Parse the fields present in one housekeeping line into `out`
// (absent fields keep their previous value).  Returns true when
// at least one field was found.  Values are sanity-bounded so a
// spliced/garbled line cannot plant an absurd state.
inline bool parse_receiver_fields(const char* line,
                                  ReceiverFields& out) {
  if (line == nullptr) return false;
  bool found = false;
  auto parse_int_after = [&](const char* key, int lo, int hi,
                             int& dst) {
    const char* p = std::strstr(line, key);
    if (p == nullptr) return;
    p += std::strlen(key);
    bool neg = false;
    if (*p == '-') { neg = true; ++p; }
    if (*p < '0' || *p > '9') return;
    long v = 0;
    while (*p >= '0' && *p <= '9') {
      v = v * 10 + (*p - '0');
      if (v > 100000) return;  // garbled splice, not a field
      ++p;
    }
    if (neg) v = -v;
    if (v < lo || v > hi) return;
    dst = static_cast<int>(v);
    found = true;
  };
  const char* gnss_on = std::strstr(line, "gnss=on");
  if (gnss_on != nullptr &&
      (gnss_on[7] == ' ' || gnss_on[7] == '\0')) {
    out.gnss_started = 1;
    found = true;
  } else if (std::strstr(line, "gnss=err") != nullptr) {
    out.gnss_started = 0;
    found = true;
  }
  parse_int_after(" l1s=", 0, 16, out.l1s_tracked);
  parse_int_after(" sat=", 0, 64, out.sat_tracked);
  parse_int_after(" selm=", 0, 7, out.sel_mask);
  // alive11: gps/l1ca/l1s/oth/used counts and C/N0 max/mean.
  // " l1ca=" does not match alive12's " l1ca_cn=" (the '=' is
  // part of the key), so the two lines stay separate.
  parse_int_after(" gps=", 0, 64, out.gps_count);
  parse_int_after(" l1ca=", 0, 64, out.l1ca_count);
  parse_int_after(" oth=", 0, 64, out.oth_count);
  parse_int_after(" used=", 0, 64, out.used_count);
  parse_int_after(" cnmax=", 0, 80, out.cn_max_dbhz);
  parse_int_after(" cnmean=", 0, 80, out.cn_mean_dbhz);
  // alive12 lists: copy the token verbatim after validating its
  // charset (digits, ':' and ',' separators, or "none"), bounded
  // by the fixed buffers; a garbled splice leaves the old value.
  auto parse_list_after = [&](const char* key, char* dst,
                              size_t cap) {
    const char* p = std::strstr(line, key);
    if (p == nullptr) return;
    p += std::strlen(key);
    size_t n = 0;
    while (p[n] != '\0' && p[n] != ' ') ++n;
    if (n == 0 || n >= cap) return;
    bool ok = true;
    if (!(n == 4 && std::strncmp(p, "none", 4) == 0)) {
      for (size_t i = 0; i < n; ++i) {
        char c = p[i];
        if (!((c >= '0' && c <= '9') || c == ':' || c == ','))
          ok = false;
      }
      // Shape: at least one "<svid>:<value>" pair.
      if (std::strchr(p, ':') == nullptr ||
          std::strchr(p, ':') >= p + n)
        ok = false;
    }
    if (!ok) return;
    std::memcpy(dst, p, n);
    dst[n] = '\0';
    found = true;
  };
  parse_list_after(" l1s_el=", out.l1s_el, sizeof(out.l1s_el));
  parse_list_after(" l1ca_cn=", out.l1ca_cn, sizeof(out.l1ca_cn));
  return found;
}

enum class ReceiverState {
  kTracking,               // frames arriving
  kAliveNoSatellite,       // receiver detected, no L1S satellite
  kAliveFrameStale,        // receiver detected, L1S tracked, no frame
  kAliveGnssError,         // receiver detected, GNSS start failed
  kNoReceiverProof,        // no heartbeat: receiver not detected
};

inline const char* receiver_state_name(ReceiverState s) {
  switch (s) {
    case ReceiverState::kTracking: return "tracking";
    case ReceiverState::kAliveNoSatellite:
      return "receiver-alive-no-satellite";
    case ReceiverState::kAliveFrameStale:
      return "receiver-alive-frame-stale";
    case ReceiverState::kAliveGnssError:
      return "receiver-alive-gnss-error";
    case ReceiverState::kNoReceiverProof:
      return "receiver-not-detected";
  }
  return "?";
}

// frame_fresh_ms: frames arrive every few seconds while
// tracking, so 30 s matches the silence threshold.
// heartbeat_fresh_ms: heartbeat period is 60 s; three missed
// beats mean the receiver proof itself is gone.
inline ReceiverState classify_receiver_state(
    bool have_frame, uint32_t frame_age_ms, bool have_heartbeat,
    uint32_t heartbeat_age_ms, const ReceiverFields& fields,
    uint32_t frame_fresh_ms = 30000,
    uint32_t heartbeat_fresh_ms = 180000) {
  if (have_frame && frame_age_ms <= frame_fresh_ms)
    return ReceiverState::kTracking;
  if (!have_heartbeat || heartbeat_age_ms > heartbeat_fresh_ms)
    return ReceiverState::kNoReceiverProof;
  if (fields.gnss_started == 0)
    return ReceiverState::kAliveGnssError;
  if (!have_frame || fields.l1s_tracked == 0)
    return ReceiverState::kAliveNoSatellite;
  return ReceiverState::kAliveFrameStale;
}

}  // namespace jpeqlite_sat

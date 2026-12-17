#pragma once
// pace_test.hpp -- pacetest scheduling: N numbered [[TEST]] chunks
// at a fixed start-to-start interval, for measuring reception rate
// on a real node (T1000-E + app).  Portable C++17, host-tested in
// firmware/dm_relay_pace_test.cpp; the sketch TX task owns the
// radio half.
//
// Contract with the TX task:
//   - poll() is called every TX loop slice with the urgent state.
//     If an urgent (EEW/J-ALERT) chunk is held or EEW processing
//     is active, poll() aborts the run (remaining chunks are
//     cancelled, not queued behind the EEW) and returns
//     kAbortedEew exactly once.  A chunk already on air is the
//     only delay an EEW can ever see from pacetest, the same
//     bound as any in-flight packet.
//   - kSend means "send chunk index() now, then call note_sent()".
//     The caller sends below held normal chunks that are already
//     due and below direct jobs (Routing ACK / NodeInfo), above
//     relay rebroadcasts, and bypasses normal pacing -- the
//     interval here IS the pacing being measured.
//   - Due times form a grid (start + i*interval).  A send delayed
//     by CAD or other traffic does not shift later grid points
//     unless it overran a whole interval, in which case the grid
//     resyncs to now+interval instead of bursting to catch up.
//     Lateness is reported so the log shows scheduled vs actual.
//
// Interval bounds: a small packet's airtime at JP LongFast
// (SF11/BW250) is ~0.65 s plus CAD, so intervals under 1 s would
// measure CAD queueing, not reception.  1..100 chunks, 1..60 s.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace jpeq_send {

struct PacePlan {
  int total = 20;
  uint32_t interval_ms = 5000;
};

// Parse pacetest arguments: "" (defaults), "N", "N interval_ms".
// Returns false on anything else (caller prints usage).
inline bool parse_pace_args(const char* args, PacePlan& plan) {
  plan = PacePlan{};
  if (!args) return true;
  while (*args == ' ') ++args;
  if (*args == '\0') return true;
  char* end = nullptr;
  long n = std::strtol(args, &end, 10);
  if (end == args || n < 1 || n > 100) return false;
  plan.total = static_cast<int>(n);
  while (*end == ' ') ++end;
  if (*end == '\0') return true;
  long interval = std::strtol(end, &end, 10);
  if (interval < 1000 || interval > 60000) return false;
  while (*end == ' ') ++end;
  if (*end != '\0') return false;
  plan.interval_ms = static_cast<uint32_t>(interval);
  return true;
}

class PaceTest {
 public:
  enum class Poll { kIdle, kWait, kSend, kAbortedEew };

  // run_tag identifies the run in the chunk text (e.g. start
  // clock "041500"), so chunks from two runs never merge in the
  // receiver's log and queue dedup never suppresses a chunk.
  void start(const PacePlan& plan, uint64_t now_ms,
             const std::string& run_tag) {
    plan_ = plan;
    tag_ = run_tag;
    sent_ = 0;
    failed_ = 0;
    late_max_ms_ = 0;
    due_ms_ = now_ms;  // first chunk immediately
    active_ = true;
  }
  void stop() { active_ = false; }
  bool active() const { return active_; }
  int total() const { return plan_.total; }
  int sent() const { return sent_; }
  int failed() const { return failed_; }
  uint32_t interval_ms() const { return plan_.interval_ms; }
  uint64_t late_max_ms() const { return late_max_ms_; }
  // 1-based index of the next chunk to send.
  int index() const { return sent_ + 1; }
  uint64_t due_ms() const { return due_ms_; }

  Poll poll(uint64_t now_ms, bool urgent) {
    if (!active_) return Poll::kIdle;
    if (urgent) {
      active_ = false;  // abort: remaining chunks cancelled
      return Poll::kAbortedEew;
    }
    return now_ms >= due_ms_ ? Poll::kSend : Poll::kWait;
  }

  std::string text() const {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "[[TEST]] pacetest %s %d/%d",
                  tag_.c_str(), index(), plan_.total);
    return buf;
  }

  // Record one send attempt at now_ms (start of TX).  Returns
  // true when that was the last chunk (run complete).
  bool note_sent(uint64_t now_ms, bool lora_ok) {
    if (!active_) return true;
    if (now_ms > due_ms_ && now_ms - due_ms_ > late_max_ms_)
      late_max_ms_ = now_ms - due_ms_;
    if (!lora_ok) ++failed_;
    ++sent_;
    if (sent_ >= plan_.total) {
      active_ = false;
      return true;
    }
    due_ms_ += plan_.interval_ms;
    if (due_ms_ <= now_ms) due_ms_ = now_ms + plan_.interval_ms;
    return false;
  }

 private:
  PacePlan plan_;
  std::string tag_;
  int sent_ = 0;
  int failed_ = 0;
  uint64_t due_ms_ = 0;
  uint64_t late_max_ms_ = 0;
  bool active_ = false;
};

}  // namespace jpeq_send

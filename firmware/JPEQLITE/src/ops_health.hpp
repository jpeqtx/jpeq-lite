// ops_health.hpp -- 0.2.20 operational-health logic (pure, host-tested
// in firmware/ops_health_test.cpp).
//
// Contents:
//  * CopyHealth: Discord/MQTT copy outcome tracking for the
//    [[SCH_TX]] ACTIVE/INACTIVE judgement.  The judgement is by
//    recorded outcomes (success / failure / drop, emergency copies
//    first), never by configuration alone, and a quiet period with
//    no copy attempts is not a failure: [[SCH_TX]] itself is sent
//    every 3 hours, so a working copy path refreshes its success
//    record at least that often, while a path that only fails is
//    caught by the failure rules below.
//  * CycleStats: one-line decision accounting for the tornado and
//    weather cycles (list / target / detail failure / stale /
//    expired / training / duplicate / sent).
//  * TornadoStages: VPHW50/51 stage record per (office, validity),
//    persisted across reboot by the sketch (state_store).
//  * Marine delayed-title suffix.  DECISION PENDING (2026-12-27):
//    the threshold (30 min from announcement) and the notation
//    " <DELAYED HH:MM>" appended to the fixed title form are the
//    proposal in jpeqlite-send-format-unification-20261220.md
//    section 4/5, adopted as the smallest form for 0.2.20.  They
//    are constants here so a later decision changes one place.
//    An old announcement is still sent; nothing is dropped for age.
//  * Non-emergency TLS deferral decisions (mail / OTA / fetch vs
//    Discord), so the sketch and the host test share the rules.
//    Emergency copies (priority <= 3) never defer.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

namespace jpeqlite_ops {

// ---- copy-path health ---------------------------------------------------

enum class CopyOutcome { kSuccess, kFailure, kDrop };

// [[SCH_TX]] cadence is 3 h; a success older than that plus margin
// with a later failure means the path has not worked for a whole
// scheduled interval.
inline constexpr uint32_t kCopySuccessWindowMs = 3u * 3600u * 1000u;
inline constexpr uint32_t kCopyPendingStaleMs = 30u * 60u * 1000u;
inline constexpr int kCopyConsecutiveFailureLimit = 3;

class CopyHealth {
 public:
  static constexpr std::size_t kRing = 64;

  // A copy entered its queue.  Pending age is judged from the
  // oldest still-pending copy.
  void note_queued(uint32_t now_ms, bool emergency) {
    if (pending_ == 0) {
      pending_since_ms_ = now_ms;
      pending_emergency_ = emergency;
    } else if (emergency) {
      pending_emergency_ = true;
    }
    ++pending_;
  }
  // A queued copy left the queue (posted, failed, or dropped by
  // the worker / evicted).  The outcome itself is recorded with
  // note_outcome().
  void note_dequeued() {
    if (pending_ > 0) --pending_;
    if (pending_ == 0) pending_emergency_ = false;
  }

  void note_outcome(CopyOutcome outcome, bool emergency,
                    uint32_t now_ms) {
    Event& e = ring_[next_];
    e = {now_ms, outcome, emergency, true};
    next_ = (next_ + 1) % kRing;
    if (count_ < kRing) ++count_;
    last_outcome_ = outcome;
    last_outcome_ms_ = now_ms;
    have_outcome_ = true;
    if (outcome == CopyOutcome::kSuccess) {
      ++success_;
      consecutive_failures_ = 0;
      emergency_unrecovered_ = false;
      last_success_ms_ = now_ms;
      have_success_ = true;
    } else {
      if (outcome == CopyOutcome::kFailure) ++failure_;
      else ++drop_;
      ++consecutive_failures_;
      if (emergency) emergency_unrecovered_ = true;
      last_failure_ms_ = now_ms;
      have_failure_ = true;
    }
  }

  struct Counts {
    uint32_t success = 0, failure = 0, drop = 0;
    uint32_t emergency_failure = 0, emergency_drop = 0;
  };
  // Outcomes inside [now-window, now]; wrap-safe millisecond ages.
  Counts counts_since(uint32_t now_ms, uint32_t window_ms) const {
    Counts c;
    for (std::size_t i = 0; i < count_; ++i) {
      const Event& e = ring_[i];
      if (!e.valid) continue;
      if (static_cast<uint32_t>(now_ms - e.at_ms) > window_ms)
        continue;
      if (e.outcome == CopyOutcome::kSuccess) ++c.success;
      else if (e.outcome == CopyOutcome::kFailure) {
        ++c.failure;
        if (e.emergency) ++c.emergency_failure;
      } else {
        ++c.drop;
        if (e.emergency) ++c.emergency_drop;
      }
    }
    return c;
  }

  // The [[SCH_TX]] judgement.  `connected` is the live transport
  // state where one exists (MQTT); Discord has no held connection
  // and passes true.  Rules, in order:
  //  1. disabled or unconfigured: inactive.
  //  2. transport down now (MQTT): inactive.
  //  3. a queued copy pending over 30 min with no success since
  //     it queued: inactive (worker wedged / queue stuck).
  //  4. an emergency copy failed or dropped and no success has
  //     followed it: inactive, however quiet it has been since.
  //  5. 3+ consecutive failures/drops with no success between:
  //     inactive.
  //  6. last outcome is a failure/drop and the last success is
  //     older than one scheduled interval (3 h), or there has
  //     never been a success and the failure is over 30 min old:
  //     inactive.
  //  7. otherwise active -- including no attempts at all (quiet
  //     period, just booted) and a recent success with a later
  //     transient failure.
  bool active(bool enabled, bool configured, bool connected,
              uint32_t now_ms) const {
    if (!enabled || !configured) return false;
    if (!connected) return false;
    if (pending_ > 0 &&
        static_cast<uint32_t>(now_ms - pending_since_ms_) >
            kCopyPendingStaleMs &&
        (!have_success_ ||
         static_cast<int32_t>(last_success_ms_ -
                              pending_since_ms_) < 0))
      return false;
    if (emergency_unrecovered_) return false;
    if (consecutive_failures_ >= kCopyConsecutiveFailureLimit)
      return false;
    if (have_outcome_ && last_outcome_ != CopyOutcome::kSuccess) {
      if (!have_success_) {
        if (static_cast<uint32_t>(now_ms - last_failure_ms_) >
            kCopyPendingStaleMs)
          return false;
      } else if (static_cast<uint32_t>(now_ms - last_success_ms_) >
                 kCopySuccessWindowMs) {
        return false;
      }
    }
    return true;
  }

  uint32_t success() const { return success_; }
  uint32_t failure() const { return failure_; }
  uint32_t drop() const { return drop_; }
  int consecutive_failures() const { return consecutive_failures_; }
  bool emergency_unrecovered() const { return emergency_unrecovered_; }
  int pending() const { return pending_; }
  bool have_success() const { return have_success_; }
  // Age of the last success, or UINT32_MAX when there is none.
  uint32_t last_success_age_ms(uint32_t now_ms) const {
    return have_success_
               ? static_cast<uint32_t>(now_ms - last_success_ms_)
               : UINT32_MAX;
  }

 private:
  struct Event {
    uint32_t at_ms = 0;
    CopyOutcome outcome = CopyOutcome::kSuccess;
    bool emergency = false;
    bool valid = false;
  };
  Event ring_[kRing];
  std::size_t next_ = 0, count_ = 0;
  uint32_t success_ = 0, failure_ = 0, drop_ = 0;
  int consecutive_failures_ = 0;
  bool emergency_unrecovered_ = false;
  bool have_outcome_ = false, have_success_ = false,
       have_failure_ = false;
  CopyOutcome last_outcome_ = CopyOutcome::kSuccess;
  uint32_t last_outcome_ms_ = 0, last_success_ms_ = 0,
           last_failure_ms_ = 0;
  int pending_ = 0;
  uint32_t pending_since_ms_ = 0;
  bool pending_emergency_ = false;
};

// ---- cycle decision accounting -------------------------------------------

struct CycleStats {
  uint32_t list = 0;          // entries in the fetched list(s)
  uint32_t list_fail = 0;     // list fetch failures this cycle
  uint32_t target = 0;        // entries of the target kind(s)
  uint32_t detail_fail = 0;   // detail fetch/parse failures
  uint32_t detail_retry = 0;  // short-interval detail retries
  uint32_t stale = 0;         // dropped: too old
  uint32_t expired = 0;       // dropped: validity already passed
  uint32_t training = 0;      // dropped: training/test telegram
  uint32_t duplicate = 0;     // dropped: processed id / stage dedup
  uint32_t sent = 0;          // messages/areas sent this cycle

  void reset() { *this = CycleStats{}; }
  // Fixed-format one line; returns bytes written (excluding NUL).
  int format(char* buf, std::size_t n, const char* tag) const {
    return std::snprintf(
        buf, n,
        "[%s] cycle list=%lu list_fail=%lu target=%lu "
        "detail_fail=%lu detail_retry=%lu stale=%lu expired=%lu "
        "training=%lu duplicate=%lu sent=%lu",
        tag, (unsigned long)list, (unsigned long)list_fail,
        (unsigned long)target, (unsigned long)detail_fail,
        (unsigned long)detail_retry, (unsigned long)stale,
        (unsigned long)expired, (unsigned long)training,
        (unsigned long)duplicate, (unsigned long)sent);
  }
};

// ---- tornado stage record --------------------------------------------------

// Stage dedup per (office, validity): 50 advisory, 51 sighting.
// A sighting after an advisory is a new fact and sends; anything
// at or below the recorded stage is a duplicate.  The sketch
// persists entries() in state_store and restores them at boot, so
// a reboot between the 51 send and a later 50 repeat of the same
// validity does not resend, and a 51 that was never sent (stage
// recorded only after a successful queueing) is not lost.
class TornadoStages {
 public:
  static constexpr std::size_t kCap = 256;
  int prev_stage(const std::string& key) const {
    for (const auto& [k, v] : entries_)
      if (k == key) return v;
    return 0;
  }
  bool should_send(const std::string& key, int stage) const {
    return stage > prev_stage(key);
  }
  void record(const std::string& key, int stage) {
    for (auto& [k, v] : entries_)
      if (k == key) {
        if (stage > v) v = stage;
        return;
      }
    entries_.push_back({key, stage});
    while (entries_.size() > kCap) entries_.erase(entries_.begin());
  }
  const std::vector<std::pair<std::string, int>>& entries() const {
    return entries_;
  }
  void restore(const std::vector<std::pair<std::string, int>>& in) {
    entries_.clear();
    for (const auto& [k, v] : in)
      if (v == 50 || v == 51) record(k, v);
  }

 private:
  std::vector<std::pair<std::string, int>> entries_;
};

// ---- marine delayed title ----------------------------------------------------

// DECISION PENDING (see header comment): threshold and notation.
inline constexpr int64_t kMarineDelayedThresholdSec = 30 * 60;

// Days from civil date (Howard Hinnant's algorithm), for turning
// the announcement datetime in a marine title into an epoch
// without depending on the local timezone database.
inline int64_t days_from_civil(int y, unsigned m, unsigned d) {
  y -= m <= 2;
  const int era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return static_cast<int64_t>(era) * 146097 +
         static_cast<int64_t>(doe) - 719468;
}

// Parse "YYYY/MM/DD HH:MM" at the first such position in `text`
// as JST and return its epoch second, or -1 when absent/invalid.
inline int64_t parse_jst_datetime_epoch(const std::string& text) {
  for (std::size_t i = 0; i + 16 <= text.size(); ++i) {
    const char* s = text.data() + i;
    auto digit = [](char c) { return c >= '0' && c <= '9'; };
    if (!(digit(s[0]) && digit(s[1]) && digit(s[2]) && digit(s[3]) &&
          s[4] == '/' && digit(s[5]) && digit(s[6]) && s[7] == '/' &&
          digit(s[8]) && digit(s[9]) && s[10] == ' ' && digit(s[11]) &&
          digit(s[12]) && s[13] == ':' && digit(s[14]) &&
          digit(s[15])))
      continue;
    int y = (s[0] - '0') * 1000 + (s[1] - '0') * 100 +
            (s[2] - '0') * 10 + (s[3] - '0');
    int mo = (s[5] - '0') * 10 + (s[6] - '0');
    int d = (s[8] - '0') * 10 + (s[9] - '0');
    int h = (s[11] - '0') * 10 + (s[12] - '0');
    int mi = (s[14] - '0') * 10 + (s[15] - '0');
    if (y < 2020 || y > 2100 || mo < 1 || mo > 12 || d < 1 || d > 31 ||
        h > 23 || mi > 59)
      return -1;
    return days_from_civil(y, static_cast<unsigned>(mo),
                           static_cast<unsigned>(d)) *
               86400 +
           h * 3600 + mi * 60 - 9 * 3600;  // JST = UTC+9
  }
  return -1;
}

// " <DELAYED HH:MM>" when the announcement in `title` is at least
// kMarineDelayedThresholdSec older than `received_epoch` (the
// reception time, JST HH:MM shown), else "".  A title without a
// readable announcement time, or a reception clock before the
// announcement, yields "" -- the warning itself is always sent.
inline std::string marine_delayed_suffix(const std::string& title,
                                         int64_t received_epoch) {
  int64_t issued = parse_jst_datetime_epoch(title);
  if (issued < 0 || received_epoch <= 0) return "";
  if (received_epoch - issued < kMarineDelayedThresholdSec)
    return "";
  int64_t jst = received_epoch + 9 * 3600;
  int hh = static_cast<int>((jst / 3600) % 24);
  int mm = static_cast<int>((jst / 60) % 60);
  char buf[24];
  std::snprintf(buf, sizeof(buf), " <DELAYED %02d:%02d>", hh, mm);
  return buf;
}

// ---- non-emergency TLS deferral ----------------------------------------------

enum class TlsJob { kDiscord, kMail, kOtaCheck, kFetch };
enum class TlsDecision {
  kProceed,
  kProceedCloseFetchFirst,  // Discord: close fetch sessions, then post
  kDeferNextCycle,          // mail/OTA: do not start; retry later
  kWaitForDiscord,          // fetch: a Discord post holds the slot
};

struct TlsInputs {
  bool urgent = false;          // emergency copy (priority <= 3)
  bool heap_tight = false;      // heap_guard conditions met
  bool fetch_session_open = false;
  bool discord_active = false;  // a Discord post is in flight
  int discord_queue_depth = 0;
  bool eew_active = false;
};

// One non-emergency TLS context at a time next to the two EEW
// WebSockets, with a fixed order: Discord closes the fetch
// session before its handshake and holds the slot until the post
// ends (fetch waits, bounded by the caller, and abandons for
// EEW); mail under heap pressure does not proceed even after its
// wait cap -- it goes to the next cycle; an OTA check defers
// while Discord copies are queued or posting, under heap
// pressure, or during EEW handling.  Urgent work always proceeds.
inline TlsDecision tls_decision(TlsJob job, const TlsInputs& in) {
  if (in.urgent) return TlsDecision::kProceed;
  switch (job) {
    case TlsJob::kDiscord:
      return in.fetch_session_open
                 ? TlsDecision::kProceedCloseFetchFirst
                 : TlsDecision::kProceed;
    case TlsJob::kMail:
      return in.heap_tight ? TlsDecision::kDeferNextCycle
                           : TlsDecision::kProceed;
    case TlsJob::kOtaCheck:
      return (in.heap_tight || in.discord_active ||
              in.discord_queue_depth > 0 || in.eew_active)
                 ? TlsDecision::kDeferNextCycle
                 : TlsDecision::kProceed;
    case TlsJob::kFetch:
      return in.discord_active ? TlsDecision::kWaitForDiscord
                               : TlsDecision::kProceed;
  }
  return TlsDecision::kProceed;
}

// Detail-fetch short retry: one retry a few seconds later only
// when it cannot pressure the EEW path or a Discord post, and the
// heap is not tight.  The caller bounds the wait and re-checks
// EEW activity while waiting.
inline bool detail_retry_allowed(bool eew_active, bool discord_active,
                                 bool heap_tight, int already_retried) {
  return already_retried < 1 && !eew_active && !discord_active &&
         !heap_tight;
}

}  // namespace jpeqlite_ops

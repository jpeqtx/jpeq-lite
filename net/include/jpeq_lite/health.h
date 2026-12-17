// Input health tracking + failover with hold-down/hysteresis.
//
// Python reference behaviour (jpeq_tx_yakitama_40.py):
//  - per-feed _feed_last_success / _feed_fail_count (line 3028): success
//    resets the consecutive-failure count, failure increments it; there is
//    no other health state machine.
//  - R8 outage is declared at 3 consecutive complete failures and notified
//    once; recovery on the first success (lines 3796-3838). Partial
//    failure (some offices) still counts as success for health, and the
//    failed offices' areas keep prior state or fall back to XML.
//  - WebSocket reconnect backoff: 3 s doubling to 30 s cap, reset on
//    connect (lines 7414-7512); disconnect counting uses a 60 s window.
//  - J-ALERT poll backoff: 10 s doubling to 60 s cap (line 7820).
//  - Wolfx jma_eq is used only when P2PQuake is disconnected or silent for
//    >= 60 s (line 7481); EEW from both sources is always accepted and
//    de-duplicated by (eventId, serial).
//
// ESP32 adaptation added here (not in Python): failover hold-down so a
// flapping primary does not cause rapid source switching. Switching to the
// fallback happens when the primary is Down; switching back requires
// `recoverySuccesses` consecutive primary successes AND a minimum dwell
// time on the fallback.
#pragma once

#include <cstdint>

namespace jpeq_lite {

enum class HealthState { kHealthy, kDegraded, kDown };

class SourceHealth {
 public:
  struct Config {
    int downAfterFailures = 3;   // R8 outage threshold in Python
    int recoverySuccesses = 2;   // hysteresis: successes needed to leave Down
  };
  SourceHealth() = default;
  explicit SourceHealth(Config cfg) : cfg_(cfg) {}

  void recordSuccess(int64_t nowEpoch);
  void recordFailure(int64_t nowEpoch);
  HealthState state() const { return state_; }
  int consecutiveFailures() const { return fails_; }
  int64_t lastSuccessEpoch() const { return lastSuccess_; }
  // Age of last success; -1 if never (resource monitor prints age=-1).
  int64_t successAgeSec(int64_t nowEpoch) const {
    return lastSuccess_ > 0 ? nowEpoch - lastSuccess_ : -1;
  }
  // True exactly once when entering Down (Python notifies once per outage).
  bool consumeOutageEvent() {
    bool v = outageEvent_;
    outageEvent_ = false;
    return v;
  }
  bool consumeRecoveryEvent() {
    bool v = recoveryEvent_;
    recoveryEvent_ = false;
    return v;
  }

 private:
  Config cfg_;
  HealthState state_ = HealthState::kHealthy;
  int fails_ = 0;
  int successesSinceDown_ = 0;
  int64_t lastSuccess_ = 0;
  bool outageEvent_ = false;
  bool recoveryEvent_ = false;
  bool wasDownNotified_ = false;
};

// Chooses primary vs fallback with hold-down.
class FailoverSelector {
 public:
  struct Config {
    int64_t minDwellSec = 120;  // stay on fallback at least this long
  };
  FailoverSelector() = default;
  explicit FailoverSelector(Config cfg) : cfg_(cfg) {}

  // Call each poll cycle. Returns true when the fallback should be used.
  bool useFallback(const SourceHealth& primary, int64_t nowEpoch);
  bool onFallback() const { return onFallback_; }

 private:
  Config cfg_;
  bool onFallback_ = false;
  int64_t fallbackSince_ = 0;
};

// Exponential backoff: init, doubling, capped (WS 3->30, J-ALERT 10->60).
class Backoff {
 public:
  Backoff(int initSec, int maxSec) : init_(initSec), max_(maxSec), cur_(initSec) {}
  int nextDelaySec() {
    int d = cur_;
    cur_ = cur_ * 2 > max_ ? max_ : cur_ * 2;
    return d;
  }
  void reset() { cur_ = init_; }
  int currentSec() const { return cur_; }

 private:
  int init_, max_, cur_;
};

}  // namespace jpeq_lite

#include "jpeq_lite/health.h"

namespace jpeq_lite {

void SourceHealth::recordSuccess(int64_t now) {
  lastSuccess_ = now;
  fails_ = 0;
  if (state_ == HealthState::kDown) {
    if (++successesSinceDown_ >= cfg_.recoverySuccesses) {
      state_ = HealthState::kHealthy;
      successesSinceDown_ = 0;
      if (wasDownNotified_) recoveryEvent_ = true;
      wasDownNotified_ = false;
    }
    // else: stay Down (hysteresis) until enough consecutive successes
  } else {
    state_ = HealthState::kHealthy;
  }
}

void SourceHealth::recordFailure(int64_t /*now*/) {
  ++fails_;
  successesSinceDown_ = 0;
  if (fails_ >= cfg_.downAfterFailures) {
    if (state_ != HealthState::kDown) {
      state_ = HealthState::kDown;
      outageEvent_ = true;  // notify once per outage
      wasDownNotified_ = true;
    }
  } else if (state_ != HealthState::kDown) {
    state_ = HealthState::kDegraded;
  }
}

bool FailoverSelector::useFallback(const SourceHealth& primary, int64_t now) {
  if (!onFallback_) {
    if (primary.state() == HealthState::kDown) {
      onFallback_ = true;
      fallbackSince_ = now;
    }
  } else {
    bool dwellDone = now - fallbackSince_ >= cfg_.minDwellSec;
    if (dwellDone && primary.state() == HealthState::kHealthy)
      onFallback_ = false;
  }
  return onFallback_;
}

}  // namespace jpeq_lite

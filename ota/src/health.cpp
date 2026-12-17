#include "jpeqlite/health.hpp"

namespace jpeqlite {

uint32_t quiet_blockers(const QuietInputs& in, const QuietThresholds& th) {
  uint32_t b = 0;
  if (in.eew_active) b |= kQuietEewActive;
  if (in.tx_queue_depth > 0) b |= kQuietQueueNotEmpty;
  if (in.ms_since_last_tx < th.min_ms_since_last_tx) b |= kQuietRecentTx;
  if (in.uptime_ms < th.min_uptime_ms) b |= kQuietRecentBoot;
  if (in.ms_since_brownout < th.min_ms_since_brownout) b |= kQuietBrownoutRecent;
  if (in.health_pending) b |= kQuietHealthPending;
  return b;
}

uint64_t Backoff::next_delay_ms(uint64_t jitter_ms) {
  uint64_t delay = base_;
  for (uint32_t i = 0; i < attempt_ && delay < cap_; ++i) {
    delay *= 2;
    if (delay > cap_) delay = cap_;
  }
  if (delay > cap_) delay = cap_;
  ++attempt_;
  uint64_t total = delay + jitter_ms;
  uint64_t hard_cap = cap_ + base_;
  return total > hard_cap ? hard_cap : total;
}

bool BootLoopDetector::record_boot(uint64_t prev_uptime_ms,
                                   bool prev_reached_health) {
  if (prev_reached_health || prev_uptime_ms >= young_ms_) {
    streak_ = 0;
    return false;
  }
  ++streak_;
  return streak_ >= threshold_;
}

}  // namespace jpeqlite

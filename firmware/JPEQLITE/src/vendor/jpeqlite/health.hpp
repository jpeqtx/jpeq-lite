// Health gate, quiet-condition evaluation, reconnect backoff and
// boot-loop detection. Portable C++17; time is supplied by the caller
// in milliseconds (monotonic), so host tests need no clock.
#pragma once
#include <cstdint>

namespace jpeqlite {

// ---- Health gate for a freshly booted OTA image ---------------------------
// The image stays ESP_OTA_IMG_PENDING_VERIFY until every required
// criterion has been observed before the deadline. The Arduino glue maps
// kConfirm -> esp_ota_mark_app_valid_cancel_rollback() and kRollback ->
// esp_ota_mark_app_invalid_rollback_and_reboot().
enum HealthCriterion : uint32_t {
  kHealthBootOk        = 1u << 0,  // reached main loop, no panic
  kHealthDictionaryOk  = 1u << 1,  // dictionary loaded + self-check passed
  kHealthRadioOk       = 1u << 2,  // SX1262 responded with expected version
  kHealthWifiOk        = 1u << 3,  // associated + IP address obtained
  kHealthTimeOk        = 1u << 4,  // clock sane (NTP or RTC) for TLS
  kHealthWebSocketOk   = 1u << 5,  // EEW WebSocket connected + authenticated
  kHealthHeapOk        = 1u << 6,  // free heap above floor after warm-up
};

enum class HealthDecision { kPending, kConfirm, kRollback };

class HealthGate {
 public:
  HealthGate(uint32_t required_mask, uint64_t start_ms, uint64_t deadline_ms)
      : required_(required_mask), start_(start_ms), deadline_(deadline_ms) {}
  void observe(uint32_t criterion_mask) { seen_ |= criterion_mask; }
  uint32_t seen() const { return seen_; }
  uint32_t missing() const { return required_ & ~seen_; }
  HealthDecision tick(uint64_t now_ms) const {
    if (missing() == 0) return HealthDecision::kConfirm;
    if (now_ms - start_ >= deadline_) return HealthDecision::kRollback;
    return HealthDecision::kPending;
  }

 private:
  uint32_t required_;
  uint32_t seen_ = 0;
  uint64_t start_;
  uint64_t deadline_;
};

// ---- Quiet condition for applying an update --------------------------------
// Applying means: reboot into a new firmware slot, or swap the active
// dictionary generation. Downloading to staging may run earlier but must
// pause while EEW is active (flash writes stall code executing from flash).
enum QuietBlocker : uint32_t {
  kQuietEewActive      = 1u << 0,
  kQuietQueueNotEmpty  = 1u << 1,
  kQuietRecentTx       = 1u << 2,  // alert burst may still be unfolding
  kQuietRecentBoot     = 1u << 3,  // let the unit prove itself first
  kQuietBrownoutRecent = 1u << 4,  // unstable power: do not write flash
  kQuietHealthPending  = 1u << 5,  // previous update not yet confirmed
};

struct QuietInputs {
  bool eew_active = false;
  uint32_t tx_queue_depth = 0;
  uint64_t ms_since_last_tx = UINT64_MAX;
  uint64_t uptime_ms = 0;
  uint64_t ms_since_brownout = UINT64_MAX;
  bool health_pending = false;
};

struct QuietThresholds {
  uint64_t min_ms_since_last_tx = 300000;  // aligned with Python design: 300 s
  uint64_t min_uptime_ms = 120000;
  uint64_t min_ms_since_brownout = 600000;
};

// Returns bitmask of QuietBlocker; 0 means quiet.
uint32_t quiet_blockers(const QuietInputs& in,
                        const QuietThresholds& th = QuietThresholds{});

// ---- Reconnect backoff ------------------------------------------------------
// Exponential with cap; jitter is supplied by the caller (e.g. from a
// hardware RNG) so this stays deterministic and testable.
class Backoff {
 public:
  Backoff(uint64_t base_ms, uint64_t cap_ms) : base_(base_ms), cap_(cap_ms) {}
  // Delay before the next attempt. jitter_ms is added after capping the
  // exponential part, and the total is capped at cap + base.
  uint64_t next_delay_ms(uint64_t jitter_ms);
  void reset() { attempt_ = 0; }
  uint32_t attempt() const { return attempt_; }

 private:
  uint64_t base_;
  uint64_t cap_;
  uint32_t attempt_ = 0;
};

// ---- Boot-loop detection ----------------------------------------------------
// The bootloader only rolls back an unconfirmed image. A confirmed image
// that later starts crashing needs this: count consecutive boots that die
// young; at the threshold the glue switches the boot slot once.
class BootLoopDetector {
 public:
  BootLoopDetector(uint32_t threshold, uint64_t young_ms)
      : threshold_(threshold), young_ms_(young_ms) {}
  // Call at each boot with the previous boot's uptime and whether it
  // reached health. Returns true when a slot switch is warranted.
  bool record_boot(uint64_t prev_uptime_ms, bool prev_reached_health);
  uint32_t streak() const { return streak_; }
  void restore_streak(uint32_t s) { streak_ = s; }  // from NVS

 private:
  uint32_t threshold_;
  uint64_t young_ms_;
  uint32_t streak_ = 0;
};

}  // namespace jpeqlite

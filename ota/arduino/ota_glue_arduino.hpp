// Arduino-ESP32 glue for the portable OTA modules.
//
// STATUS: compile-unverified. No Arduino toolchain was available when this
// was written (2026-12-13); nothing here has been built or run on a device.
// It exists to pin down the exact ESP-IDF/Arduino calls the design relies
// on, so the integration stage can check them one by one. Do not ship it
// as-is.
#pragma once
#ifdef ARDUINO

#include <Arduino.h>
#include <Update.h>
#include <esp_ota_ops.h>
#include <esp_system.h>
#include <esp_task_wdt.h>

#include "jpeqlite/health.hpp"
#include "jpeqlite/manifest.hpp"
#include "jpeqlite/sha256.hpp"

// CRITICAL: Arduino-ESP32's initArduino() confirms a pending-verify image
// before setup() runs, which silently disables bootloader rollback.
// Defining this hook (C linkage, weak symbol in the core) defers the
// confirmation to HealthGate. Verify against the exact core version used:
// cores/esp32/esp32-hal-misc.c, verifyRollbackLater().
extern "C" bool verifyRollbackLater() { return true; }

namespace jpeqlite_arduino {

// True when this boot is the first boot of a freshly OTA-written image.
inline bool ota_pending_verify() {
  const esp_partition_t* running = esp_ota_get_running_partition();
  esp_ota_img_states_t state;
  return running != nullptr &&
         esp_ota_get_state_partition(running, &state) == ESP_OK &&
         state == ESP_OTA_IMG_PENDING_VERIFY;
}

// Map the portable health decision onto the bootloader handshake.
// kPending: do nothing yet. The deadline inside HealthGate guarantees a
// decision; a hang before that is caught by the task watchdog, and the
// resulting reset while still pending makes the bootloader roll back.
inline void apply_health_decision(jpeqlite::HealthDecision decision) {
  if (!ota_pending_verify()) return;
  if (decision == jpeqlite::HealthDecision::kConfirm) {
    esp_ota_mark_app_valid_cancel_rollback();
  } else if (decision == jpeqlite::HealthDecision::kRollback) {
    esp_ota_mark_app_invalid_rollback_and_reboot();  // does not return
  }
}

// Manual slot switch for the boot-loop case (confirmed image that later
// starts crashing): point otadata at the other slot and reboot. The
// caller records the switch in NVS first so it happens at most once per
// version pair and cannot ping-pong.
inline bool switch_to_other_slot_and_reboot() {
  const esp_partition_t* other = esp_ota_get_next_update_partition(nullptr);
  if (other == nullptr) return false;
  if (esp_ota_set_boot_partition(other) != ESP_OK) return false;
  esp_restart();
  return true;  // unreachable
}

// Stream a firmware image into the inactive slot, hashing as bytes pass.
// The boot slot only changes in Update.end(), after the SHA-256 matches
// the manifest; on any mismatch Update.abort() leaves the running image
// as the boot image. `source` is filled in by the integration stage
// (HTTPS client); chunk size 4 KiB keeps flash-write stalls bounded and
// lets the caller pause between chunks while EEW is active.
struct FirmwareWriter {
  jpeqlite::Sha256 hasher;
  uint64_t written = 0;
  bool begin(uint64_t expected_size) {
    hasher.reset();
    written = 0;
    return Update.begin(expected_size, U_FLASH);
  }
  bool write_chunk(const uint8_t* data, size_t len) {
    hasher.update(data, len);
    if (Update.write(const_cast<uint8_t*>(data), len) != len) return false;
    written += len;
    return true;
  }
  bool finish(const std::string& expected_sha256_hex, uint64_t expected_size) {
    if (written != expected_size) {
      Update.abort();
      return false;
    }
    uint8_t digest[32];
    hasher.finish(digest);
    static const char* kHex = "0123456789abcdef";
    std::string hex;
    for (uint8_t b : digest) {
      hex.push_back(kHex[b >> 4]);
      hex.push_back(kHex[b & 0xF]);
    }
    if (!jpeqlite::hex_equal_ct(hex, expected_sha256_hex)) {
      Update.abort();
      return false;
    }
    return Update.end(true);  // sets boot slot; caller reboots when quiet
  }
  void abort() { Update.abort(); }
};

// Task watchdog: subscribe the calling task. Feed only on observed
// progress (see design doc), never from a timer that could mask a hang.
inline bool watchdog_subscribe_self(uint32_t timeout_ms) {
  esp_task_wdt_config_t cfg = {};
  cfg.timeout_ms = timeout_ms;
  cfg.idle_core_mask = 0;  // do not watch idle tasks; watch real tasks
  cfg.trigger_panic = true;
  if (esp_task_wdt_reconfigure(&cfg) != ESP_OK) return false;
  return esp_task_wdt_add(nullptr) == ESP_OK;
}
inline void watchdog_feed() { esp_task_wdt_reset(); }

inline const char* reset_reason_name() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON: return "poweron";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_TASK_WDT: return "task_wdt";
    case ESP_RST_INT_WDT: return "int_wdt";
    case ESP_RST_PANIC: return "panic";
    case ESP_RST_SW: return "software";
    case ESP_RST_DEEPSLEEP: return "deepsleep";
    default: return "other";
  }
}

}  // namespace jpeqlite_arduino
#endif  // ARDUINO

#pragma once
// settings_ui.hpp -- TFT touch settings logic (portable, host-tested).
// The sketch owns drawing/touch; this header owns the item list,
// value stepping and button-row layout so the rules are testable
// without the panel.  Layout rule (2026-12-08, YNGMT): button rows
// adapt to display width; labels are never crushed vertically --
// if a row does not fit, fewer buttons per row (paging) instead.

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "../config/runtime_config.hpp"

namespace jpeq_settings {

using jpeq_lite::runtime_config::RuntimeConfig;

// Display-task stack budget (2026-12-17 crash loop, build flashed
// 09:55 JST): display_task's frame measured from the ELF prologue
// (entry a1, N) grew 3152 -> 4336 bytes when the settings screen
// added a RuntimeConfig working copy plus cfg_snapshot()
// temporaries, while the task stack stayed 6144 bytes in PSRAM.
// The first Serial.printf (Print::printf -> vsnprintf ->
// _svfprintf_r, ~1.6 KiB below the frame) then wrote into the
// FreeRTOS stack canary: "Stack canary watchpoint triggered
// (display)" on every boot (50 boots in the 10:14 log; deeper
// overruns surfaced as Double exception).  The stack is PSRAM,
// so size it for the frame plus deep callees (printf float
// formatting, draw_region/Adafruit, apply_config) plus interrupt
// reserve, and keep the big display locals static in the sketch.
// Re-measure the frame (objdump entry a1, N) after adding locals
// to display_task; this constant must stay well above it.
inline constexpr int kDisplayTaskFrameBytesMeasured = 4336;
inline constexpr int kDisplayTaskStackBytes = 16384;
static_assert(kDisplayTaskStackBytes >=
                  kDisplayTaskFrameBytesMeasured + 8192,
              "display stack must leave >=8 KiB below the frame "
              "for printf/draw callees and interrupts");

enum class Item : int {
  kEqThreshold = 0,
  kEewThreshold,
  kWeatherLevel,
  kMarineLevel,
  kMarineEnable,
  kSatelliteEnable,
  kLora,
  kMqtt,
  kDiscord,
  kScheduledTest,
  kScheduledHours,
  kBrightness,
  kAutoOff,
  kCount,
};

inline const char* label(Item it) {
  switch (it) {
    case Item::kEqThreshold: return "EQ intensity >=";
    case Item::kEewThreshold: return "EEW intensity >=";
    case Item::kWeatherLevel: return "Weather Lv. >=";
    case Item::kMarineLevel: return "Marine Lv. >=";
    case Item::kMarineEnable: return "Marine warning";
    case Item::kSatelliteEnable: return "Satellite RX";
    case Item::kLora: return "Send LoRa";
    case Item::kMqtt: return "Send MQTT";
    case Item::kDiscord: return "Send Discord";
    case Item::kScheduledTest: return "Scheduled test";
    case Item::kScheduledHours: return "Test hours";
    case Item::kBrightness: return "Brightness";
    case Item::kAutoOff: return "Auto display off";
    default: return "";
  }
}

inline bool is_toggle(Item it) {
  return it == Item::kMarineEnable || it == Item::kSatelliteEnable ||
         it == Item::kLora || it == Item::kMqtt ||
         it == Item::kDiscord || it == Item::kScheduledTest;
}

inline const char* scale_label(int scale) {
  switch (scale) {
    case 0: return "0";
    case 10: return "1";
    case 20: return "2";
    case 30: return "3";
    case 40: return "4";
    case 45: return "5-";
    case 50: return "5+";
    case 55: return "6-";
    case 60: return "6+";
    case 70: return "7";
    default: return "?";
  }
}

// Scheduled-test hour presets cycled by +/- (editing 24 toggles
// on a 320px panel is worse than presets; serial cfg can set any
// list).  Index of the current list, or -1 for a custom list.
inline const std::vector<std::vector<int>>& hour_presets() {
  static const std::vector<std::vector<int>> kPresets = {
      {9, 12, 15, 18, 21},
      {9, 21},
      {0, 3, 6, 9, 12, 15, 18, 21},
      {12},
  };
  return kPresets;
}
inline int hour_preset_index(const RuntimeConfig& c) {
  const auto& presets = hour_presets();
  for (size_t i = 0; i < presets.size(); ++i) {
    if (static_cast<int>(presets[i].size()) !=
        c.scheduled_test_hour_count)
      continue;
    bool same = true;
    for (size_t j = 0; j < presets[i].size(); ++j)
      if (presets[i][j] != c.scheduled_test_hours[j]) same = false;
    if (same) return static_cast<int>(i);
  }
  return -1;
}

inline std::string value_text(const RuntimeConfig& c, Item it) {
  char buf[64];
  switch (it) {
    case Item::kEqThreshold: return scale_label(c.min_sendo_scale);
    case Item::kEewThreshold: return scale_label(c.eew_min_scale);
    case Item::kWeatherLevel:
      std::snprintf(buf, sizeof(buf), "Lv.%d", c.weather_min_level);
      return buf;
    case Item::kMarineLevel:
      if (c.marine_min_level <= 1) return "ALL";
      std::snprintf(buf, sizeof(buf), "Lv.%d", c.marine_min_level);
      return buf;
    case Item::kMarineEnable: return c.enable_marine ? "ON" : "OFF";
    case Item::kSatelliteEnable:
      return c.enable_satellite ? "ON" : "OFF";
    case Item::kLora: return c.use_lora ? "ON" : "OFF";
    case Item::kMqtt: return c.use_mqtt ? "ON" : "OFF";
    case Item::kDiscord: return c.enable_discord ? "ON" : "OFF";
    case Item::kScheduledTest:
      return c.use_scheduled_test ? "ON" : "OFF";
    case Item::kScheduledHours: {
      std::string s;
      for (int i = 0; i < c.scheduled_test_hour_count; ++i) {
        if (i) s += ",";
        s += std::to_string(c.scheduled_test_hours[i]);
      }
      return s;
    }
    case Item::kBrightness:
      std::snprintf(buf, sizeof(buf), "%d%%", c.display_brightness);
      return buf;
    case Item::kAutoOff:
      if (c.display_auto_off_sec == 0) return "NEVER";
      std::snprintf(buf, sizeof(buf), "%ds", c.display_auto_off_sec);
      return buf;
    default: return "";
  }
}

inline int step_scale(int scale, int dir) {
  static const int kSteps[] = {0, 10, 20, 30, 40, 45, 50, 55, 60, 70};
  int idx = 0;
  for (int i = 0; i < 10; ++i)
    if (kSteps[i] <= scale) idx = i;
  idx += dir;
  if (idx < 0) idx = 0;
  if (idx > 9) idx = 9;
  return kSteps[idx];
}

// Adjust one item by dir (-1/+1; toggles flip either way).
// Returns true if the value changed.
inline bool adjust(RuntimeConfig& c, Item it, int dir) {
  RuntimeConfig before = c;
  switch (it) {
    case Item::kEqThreshold:
      c.min_sendo_scale = step_scale(c.min_sendo_scale, dir);
      break;
    case Item::kEewThreshold:
      c.eew_min_scale = step_scale(c.eew_min_scale, dir);
      break;
    case Item::kWeatherLevel:
      c.weather_min_level += dir;
      if (c.weather_min_level < 1) c.weather_min_level = 1;
      if (c.weather_min_level > 5) c.weather_min_level = 5;
      break;
    case Item::kMarineLevel:
      c.marine_min_level += dir;
      if (c.marine_min_level < 1) c.marine_min_level = 1;
      if (c.marine_min_level > 4) c.marine_min_level = 4;
      break;
    case Item::kMarineEnable: c.enable_marine = !c.enable_marine; break;
    case Item::kSatelliteEnable:
      c.enable_satellite = !c.enable_satellite;
      break;
    case Item::kLora: c.use_lora = !c.use_lora; break;
    case Item::kMqtt: c.use_mqtt = !c.use_mqtt; break;
    case Item::kDiscord: c.enable_discord = !c.enable_discord; break;
    case Item::kScheduledTest:
      c.use_scheduled_test = !c.use_scheduled_test;
      break;
    case Item::kScheduledHours: {
      const auto& presets = hour_presets();
      int idx = hour_preset_index(c);
      idx = (idx < 0) ? 0
                      : (idx + dir + static_cast<int>(presets.size())) %
                            static_cast<int>(presets.size());
      c.scheduled_test_hour_count =
          static_cast<int>(presets[idx].size());
      for (size_t i = 0; i < presets[idx].size(); ++i)
        c.scheduled_test_hours[i] = presets[idx][i];
      break;
    }
    case Item::kBrightness:
      c.display_brightness += dir * 10;
      if (c.display_brightness < 10) c.display_brightness = 10;
      if (c.display_brightness > 100) c.display_brightness = 100;
      break;
    case Item::kAutoOff: {
      static const int kSteps[] = {0, 30, 60, 120, 300, 600};
      int idx = 0;
      for (int i = 0; i < 6; ++i)
        if (kSteps[i] <= c.display_auto_off_sec) idx = i;
      idx += dir;
      if (idx < 0) idx = 0;
      if (idx > 5) idx = 5;
      c.display_auto_off_sec = kSteps[idx];
      break;
    }
    default: break;
  }
  return !jpeq_lite::runtime_config::equal(before, c);
}

// Button-row layout: given natural button widths and the display
// width, split into rows that fit (never shrink a button below
// its natural width).  Returns row start indices.
inline std::vector<int> layout_rows(const std::vector<int>& widths,
                                    int display_width, int gap) {
  std::vector<int> rows;
  int x = 0;
  for (size_t i = 0; i < widths.size(); ++i) {
    if (i == 0 || x + widths[i] > display_width) {
      rows.push_back(static_cast<int>(i));
      x = widths[i];
    } else {
      x += gap + widths[i];
    }
  }
  return rows;
}

}  // namespace jpeq_settings

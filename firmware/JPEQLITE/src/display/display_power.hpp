#pragma once
// display_power.hpp -- pure brightness/timeout logic (host-tested).
// MSP2807 backlight LED is hardwired to 3V3 (no GPIO/PWM), and
// ILI9341 WRDISBV only drives a panel CTRL/backlight output this
// module does not wire up, so brightness is applied by scaling
// RGB565 pixel values before blit (software dimming).  It really
// darkens the image; true backlight control needs the LED pin
// moved to a GPIO through a transistor/resistor for PWM.
#include <cstdint>

namespace jpeq_display {

inline int clamp_brightness(int percent) {
  return percent < 10 ? 10 : percent > 100 ? 100 : percent;
}

inline uint16_t dim_rgb565(uint16_t px, int percent) {
  percent = clamp_brightness(percent);
  if (percent >= 100) return px;
  uint32_t r = (px >> 11) & 0x1F;
  uint32_t g = (px >> 5) & 0x3F;
  uint32_t b = px & 0x1F;
  r = r * percent / 100;
  g = g * percent / 100;
  b = b * percent / 100;
  return static_cast<uint16_t>((r << 11) | (g << 5) | b);
}

// Timeout fires only when enabled, panel on, settings closed.
inline bool display_timed_out(int auto_off_sec, bool display_on,
                              bool settings_open, uint32_t now_ms,
                              uint32_t last_activity_ms) {
  if (auto_off_sec <= 0 || !display_on || settings_open) return false;
  return now_ms - last_activity_ms >
         static_cast<uint32_t>(auto_off_sec) * 1000u;
}

}  // namespace jpeq_display

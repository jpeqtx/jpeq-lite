#pragma once
// tft_display.hpp -- MSP2807 (ILI9341-family 240x320 SPI) display for
// the spare XIAO ESP32S3, landscape 320x240, based on the proven
// Adafruit libraries vendored under adafruit/ (Adafruit_ILI9341
// 1.7.1, Adafruit GFX 2.0.1, Adafruit BusIO 1.17.4; BSD/MIT, see
// adafruit/LICENSE-*.txt and adafruit/README-vendored.md).
//
// Why not the previous home-grown driver: its ASCII font table was
// copied from DcReportManagerTx.ino v1.14 (prepared, never
// device-verified), whose table differs from the device-verified
// Msp2807Test.ino FONT in 18 of 41 glyphs (D F G H L M N T U V W Y Z
// 2 3 6 7 9), and it redrew cleared regions glyph-by-glyph every
// second, which flickered vertically on the real panel
// (2026-12-13 photo).  Display code must be diffed against the
// device-verified reference before any delivery; a host compile is
// not display verification.
//
// Wiring (verified): CS=D4(GPIO5), DC=D5(GPIO6), RESET held at 3V3
// (rst=-1, software reset in Adafruit begin), SDI=D10/SCK=D8/SDO=D9
// shared with the Wio-SX1262 under separate chip selects, backlight
// LED to 3V3, touch T_CS=D1(GPIO2) XPT2046 polled by the
// sketch display task (T_CLK/T_DIN/T_DO shared SPI, T_IRQ NC).
// setRotation(3) gives MADCTL 0xE8 (MX+MY+MV+BGR), the same value
// the verified Msp2807Test.ino used.  SPI clock 10 MHz, as verified
// on the breadboard wiring.
//
// Flicker/EEW isolation: text is rendered into a PSRAM canvas
// (GFXcanvas16) with no SPI traffic, then blitted in 4-row bands.
// The shared SPI mutex is held only for one band, and the caller
// can abort between bands when EEW handling starts.  Unchanged
// regions are not redrawn at all (sketch compares strings).

#include <Arduino.h>
#include <SPI.h>
#include <esp_heap_caps.h>

#include <cstdint>
#include <cstring>

#include "adafruit/Adafruit_GFX.h"
#include "adafruit/Adafruit_ILI9341.h"
#include "jpfont.h"
#include "display_power.hpp"
#include "shot_encode.hpp"
#include "ui_fonts.h"

#ifndef TFT_INVERT
#define TFT_INVERT 0
#endif

namespace jpeq_display {

// Implemented by the sketch (shared SPI bus mutex).
void spi_lock();
void spi_unlock();

inline constexpr int kWidth = 320;
inline constexpr int kHeight = 240;
inline constexpr int kPinCs = 5;       // D4
inline constexpr int kPinDc = 6;       // D5
inline constexpr int kPinTouchCs = 2;  // D1, XPT2046 chip select

struct SpiGuard {
  SpiGuard() { spi_lock(); }
  ~SpiGuard() { spi_unlock(); }
};

// GFXcanvas16 with its buffer in PSRAM (internal RAM stays free).
struct PsramCanvas : public GFXcanvas16 {
  PsramCanvas(uint16_t w, uint16_t h) : GFXcanvas16(w, h, false) {
    buffer = static_cast<uint16_t*>(heap_caps_malloc(
        static_cast<size_t>(w) * h * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    buffer_owned = false;  // leaked for program life, by design
  }
  bool ok() const { return buffer != nullptr; }
};

class TftDisplay {
 public:
  TftDisplay() : tft_(kPinCs, kPinDc, -1), canvas_(kWidth, kCanvasH) {
    // Shadow framebuffer for screenshots (320x240 RGB565 in PSRAM).
    // Every blitted band is copied here, so `shot` dumps exactly
    // what was sent to the panel without reading GRAM back.
    shadow_ = static_cast<uint16_t*>(heap_caps_malloc(
        kWidth * kHeight * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (shadow_) std::memset(shadow_, 0, kWidth * kHeight * 2);
  }

  void begin() {
    pinMode(kPinTouchCs, OUTPUT);
    digitalWrite(kPinTouchCs, HIGH);  // touch deselected until polled
    {
      SpiGuard guard;
      tft_.begin(10000000);  // 10 MHz, as device-verified
      tft_.setRotation(3);   // MADCTL 0xE8, landscape, as verified
      tft_.invertDisplay(TFT_INVERT != 0);
      tft_.fillScreen(0x0000);
    }
    ready_ = canvas_.ok() && shadow_ != nullptr;
  }

  bool ready() const { return ready_; }

  // Brightness (2026-12-17, YNGMT: must actually work).  The
  // MSP2807 backlight LED is hardwired to 3V3, so WRDISBV has no
  // wired output to drive; send it anyway (standard ILI9341,
  // ignored if unwired) AND scale RGB565 values in draw_region,
  // which visibly dims.  True backlight PWM needs the LED pin
  // rewired to a GPIO via transistor/resistor.
  void set_brightness(int percent) {
    brightness_ = clamp_brightness(percent);
    if (!ready_) return;
    SpiGuard guard;
    uint8_t ctrl = 0x2C;  // BCTRL on, DD on, BL on
    tft_.sendCommand(0x53, &ctrl, 1);  // WRCTRLD
    uint8_t bv = static_cast<uint8_t>(brightness_ * 255 / 100);
    tft_.sendCommand(0x51, &bv, 1);    // WRDISBV
  }
  int brightness() const { return brightness_; }
  void assert_panel() {
    if (!ready_) return;
    SpiGuard guard;
    tft_.setRotation(3);
    tft_.sendCommand(0x29);  // DISPON
  }
  // Timeout off: black fill ONLY, panel stays on.  On this
  // MSP2807/ILI9341 with backlight hardwired to 3V3, DISPOFF /
  // SLPIN show WHITE (2026-12-17 device: auto-off whiteout),
  // regardless of GRAM.  Black GRAM with DISPON is dark.
  // Wake: rotation + DISPON; caller redraws everything.
  void set_display_on(bool on) {
    if (!ready_) return;
    SpiGuard guard;
    if (on) {
      tft_.setRotation(3);
      tft_.sendCommand(0x29);  // DISPON
    } else {
      tft_.fillScreen(0x0000);
    }
    std::memset(shadow_, 0, kWidth * kHeight * 2);
  }

  // Render one region into the canvas, then blit it in 4-row bands.
  // draw_fn receives the canvas (origin at region top-left) after it
  // has been filled with bg.  abort_fn, if given and returning true
  // between bands, stops the blit (region may be partly updated;
  // caller redraws it later).  Returns true if fully blitted.
  template <typename DrawFn, typename AbortFn>
  bool draw_region(int x, int y, int w, int h, uint16_t bg,
                   DrawFn draw_fn, AbortFn abort_fn) {
    if (!ready_ || w <= 0 || h <= 0 || h > kCanvasH || w > kWidth)
      return false;
    canvas_.fillScreen(bg);
    draw_fn(canvas_);
    uint16_t* buf = canvas_.getBuffer();
    if (brightness_ < 100)
      for (int r = 0; r < h; ++r)
        for (int i = 0; i < w; ++i)
          buf[r * kWidth + i] =
              dim_rgb565(buf[r * kWidth + i], brightness_);
    for (int band = 0; band < h; band += 4) {
      if (band > 0 && abort_fn()) return false;
      int band_h = h - band < 4 ? h - band : 4;
      {
        SpiGuard guard;
        tft_.drawRGBBitmap(x, y + band, buf + band * kWidth, w, band_h);
      }
      for (int r = 0; r < band_h; ++r)
        std::memcpy(shadow_ + (y + band + r) * kWidth + x,
                    buf + (band + r) * kWidth, w * 2);
    }
    return true;
  }

  // Mixed UTF-8 text into a canvas with wrapping.  ASCII uses the
  // Adafruit GFX built-in font (glcdfont, 6x8 cell at scale 1);
  // Japanese uses Shinonome Gothic 14-dot from jpfont.h (the face
  // finally chosen; jpfont.h is byte-identical to the verified
  // Msp2807Test copy).  Line height 18 px.
  static void draw_mixed_text(GFXcanvas16& c, int x, int y, int max_x,
                              const char* s, int scale, uint16_t fg,
                              int max_lines) {
    const int line_h = 18;
    int cx = x;
    int lines = 1;
    c.setTextSize(static_cast<uint8_t>(scale));
    c.setTextColor(fg);
    c.setTextWrap(false);
    while (*s && lines <= max_lines) {
      uint8_t ch = static_cast<uint8_t>(*s);
      if (ch == '\n') {
        ++s;
        cx = x;
        y += line_h;
        ++lines;
        continue;
      }
      uint32_t code;
      int adv;
      if (ch < 0x80) {
        code = ch;
        ++s;
        adv = 6 * scale;
      } else if ((ch & 0xE0) == 0xC0 && s[1]) {
        code = ((ch & 0x1F) << 6) | (s[1] & 0x3F);
        s += 2;
        adv = 14;
      } else if ((ch & 0xF0) == 0xE0 && s[1] && s[2]) {
        code = ((ch & 0x0F) << 12) | ((s[1] & 0x3F) << 6) | (s[2] & 0x3F);
        s += 3;
        adv = 14;
      } else {
        ++s;
        continue;
      }
      if (cx + adv > max_x) {
        cx = x;
        y += line_h;
        ++lines;
        if (lines > max_lines) break;
      }
      if (code < 0x80) {
        // Baseline-align ASCII (8*scale tall) in the 18px line.
        int gy = y + (18 - 8 * scale) / 2;
        if (gy < y) gy = y;
        c.setCursor(cx, gy);
        c.write(static_cast<uint8_t>(code));
      } else {
        draw_jp_glyph(c, cx, y + 2, code, fg);
      }
      cx += adv;
    }
  }

  // ---- anti-aliased proportional UI text (ui_fonts.h) -------------
  // Noto Sans rasterised at panel sizes, 4-bit alpha, blended over
  // whatever is already in the canvas.  Japanese codepoints fall
  // back to Shinonome 14-dot (1-bit, baseline-aligned to the line).
  static constexpr uint16_t rgb(uint8_t r, uint8_t g, uint8_t b) {
    return static_cast<uint16_t>(((r & 0xF8) << 8) | ((g & 0xFC) << 3) |
                                 (b >> 3));
  }

  static int text_width(const UiFont& f, const char* s) {
    int w = 0;
    while (*s) {
      uint8_t ch = static_cast<uint8_t>(*s);
      if (ch < 0x80) {
        if (ch >= f.first && ch <= f.last)
          w += f.glyphs[ch - f.first].adv;
        ++s;
      } else {
        s += (ch & 0xE0) == 0xC0 ? 2 : (ch & 0xF0) == 0xE0 ? 3 : 1;
        w += 14;
      }
    }
    return w;
  }

  // One line, baseline at y.  Glyphs that would cross max_x are not
  // drawn at all, so text can never touch the panel edge.
  static int draw_text_aa(GFXcanvas16& c, int x, int baseline, int max_x,
                          const UiFont& f, const char* s, uint16_t fg) {
    int cx = x;
    while (*s) {
      uint8_t ch = static_cast<uint8_t>(*s);
      if (ch < 0x80) {
        ++s;
        if (ch < f.first || ch > f.last) continue;
        const UiGlyph& g = f.glyphs[ch - f.first];
        if (cx + g.adv > max_x) break;
        blit_glyph(c, cx + g.xo, baseline + g.yo, f, g, fg);
        cx += g.adv;
      } else {
        uint32_t code;
        if ((ch & 0xE0) == 0xC0 && s[1]) {
          code = ((ch & 0x1F) << 6) | (s[1] & 0x3F);
          s += 2;
        } else if ((ch & 0xF0) == 0xE0 && s[1] && s[2]) {
          code = ((ch & 0x0F) << 12) | ((s[1] & 0x3F) << 6) |
                 (s[2] & 0x3F);
          s += 3;
        } else {
          ++s;
          continue;
        }
        if (cx + 14 > max_x) break;
        draw_jp_glyph(c, cx, baseline - 12, code, fg);
        cx += 14;
      }
    }
    return cx;
  }

  // Word-wrapped text; first baseline at y.  Breaks at spaces when
  // possible, otherwise by character (long tokens, Japanese).
  static void draw_wrapped_aa(GFXcanvas16& c, int x, int y, int max_x,
                              const UiFont& f, const char* s,
                              uint16_t fg, int line_h, int max_lines) {
    int lines = 0;
    const char* p = s;
    while (*p && lines < max_lines) {
      while (*p == ' ' || *p == '\n') ++p;
      if (!*p) break;
      // Find the longest prefix fitting max_x, preferring a space.
      int w = 0, fit = 0, last_space = -1;
      const char* q = p;
      while (*q && *q != '\n') {
        uint8_t ch = static_cast<uint8_t>(*q);
        int adv, len;
        if (ch < 0x80) {
          adv = (ch >= f.first && ch <= f.last)
                    ? f.glyphs[ch - f.first].adv : 0;
          len = 1;
        } else {
          adv = 14;
          len = (ch & 0xE0) == 0xC0 ? 2 : (ch & 0xF0) == 0xE0 ? 3 : 1;
        }
        if (x + w + adv > max_x) break;
        if (ch == ' ') last_space = static_cast<int>(q - p);
        w += adv;
        q += len;
        fit = static_cast<int>(q - p);
      }
      int take = fit;
      if (*q && *q != '\n' && last_space > 0) take = last_space;
      if (take == 0) break;  // cannot fit even one glyph
      char buf[160];
      int n = take < static_cast<int>(sizeof(buf)) - 1
                  ? take : static_cast<int>(sizeof(buf)) - 1;
      std::memcpy(buf, p, n);
      buf[n] = '\0';
      draw_text_aa(c, x, y + lines * line_h, max_x, f, buf, fg);
      p += take;
      ++lines;
    }
  }

  // Dump the shadow framebuffer to serial (SHOT-BEGIN..SHOT-END).
  // Called only from the display task when no EEW is active.
  void dump_shot() {
    if (!ready_) {
      Serial.println("[shot] display not ready");
      return;
    }
    std::vector<uint8_t> rle =
        shot_rle_encode(shadow_, kWidth * kHeight);
    uint32_t crc = shot_crc32(rle.data(), rle.size());
    Serial.printf("SHOT-BEGIN w=%d h=%d fmt=rgb565-rle bytes=%u "
                  "crc32=%08lx\n",
                  kWidth, kHeight, (unsigned)rle.size(),
                  (unsigned long)crc);
    std::string b64 = shot_base64(rle.data(), rle.size());
    for (size_t i = 0; i < b64.size(); i += 76)
      Serial.println(b64.substr(i, 76).c_str());
    Serial.println("SHOT-END");
  }

 private:
  static constexpr int kCanvasH = 128;  // tallest region (expanded RX/TX card)

  static void blit_glyph(GFXcanvas16& c, int x, int y, const UiFont& f,
                         const UiGlyph& g, uint16_t fg) {
    uint16_t* buf = c.getBuffer();
    const int fr = (fg >> 11) & 0x1F, fg6 = (fg >> 5) & 0x3F,
              fb = fg & 0x1F;
    for (int row = 0; row < g.h; ++row) {
      int py = y + row;
      if (py < 0 || py >= c.height()) continue;
      for (int col = 0; col < g.w; ++col) {
        int px = x + col;
        if (px < 0 || px >= c.width()) continue;
        int idx = row * g.w + col;
        uint8_t packed = f.bitmap[g.offset + idx / 2];
        int a = (idx & 1) ? (packed & 0x0F) : (packed >> 4);
        if (!a) continue;
        uint16_t& dst = buf[py * c.width() + px];
        if (a == 15) {
          dst = fg;
        } else {
          int br = (dst >> 11) & 0x1F, bg6 = (dst >> 5) & 0x3F,
              bb = dst & 0x1F;
          int r = br + (fr - br) * a / 15;
          int gg = bg6 + (fg6 - bg6) * a / 15;
          int b = bb + (fb - bb) * a / 15;
          dst = static_cast<uint16_t>((r << 11) | (gg << 5) | b);
        }
      }
    }
  }

  static const uint8_t* jp_glyph(uint16_t code) {
    int lo = 0, hi = JPFONT_COUNT - 1;
    while (lo <= hi) {
      int mid = (lo + hi) / 2;
      if (JPFONT_CODE[mid] == code) return &JPFONT_DATA[mid * 28];
      if (JPFONT_CODE[mid] < code) lo = mid + 1; else hi = mid - 1;
    }
    return nullptr;
  }

  static void draw_jp_glyph(GFXcanvas16& c, int x, int y, uint32_t code,
                            uint16_t fg) {
    const uint8_t* g = jp_glyph(static_cast<uint16_t>(code));
    for (int row = 0; row < 14; ++row)
      for (int col = 0; col < 14; ++col) {
        bool on = g && (g[row * 2 + col / 8] & (0x80 >> (col % 8)));
        if (!g) on = (col == 0 || row == 0 || col == 13 || row == 13);
        if (on) c.drawPixel(x + col, y + row, fg);
      }
  }

  Adafruit_ILI9341 tft_;
  PsramCanvas canvas_;
  uint16_t* shadow_ = nullptr;
  bool ready_ = false;
  int brightness_ = 100;
};

}  // namespace jpeq_display

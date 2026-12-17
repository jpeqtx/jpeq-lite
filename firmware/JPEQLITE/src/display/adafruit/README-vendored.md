# Vendored Adafruit display libraries

Copied 2026-12-13 from GitHub, unmodified except `#include <Adafruit_*.h>`
changed to `#include "Adafruit_*.h"` so the sketch builds standalone
in Arduino IDE with no library-manager install:

- Adafruit_ILI9341 1.7.1 — https://github.com/adafruit/Adafruit_ILI9341
  (commit 432ca96445580b58c5d5bf914dd8aa915a0bae6e)
- Adafruit GFX Library 2.0.1 — https://github.com/adafruit/Adafruit-GFX-Library
  (commit 2f0b8dfb1ac8f1d8efefe6eca3d9b04dd8df4cf3), BSD licence,
  see LICENSE-Adafruit-GFX.txt. Includes glcdfont.c (built-in 5x7 font).
- Adafruit BusIO 1.17.4 — https://github.com/adafruit/Adafruit_BusIO
  (commit 3b8364267c3ee6e16bad91bc2101aefbd5b5915f), MIT licence,
  see LICENSE-Adafruit-BusIO.txt.

Why: the previous home-grown driver garbled glyphs and flickered on
the real panel (2026-12-13). Its ASCII font table came from
DcReportManagerTx.ino v1.14 (prepared, never device-verified) and
differs from the device-verified Msp2807Test.ino FONT in 18 of 41
glyphs. Display code must be diffed against the device-verified
reference before any delivery; a host compile is not display
verification. send_test.cpp now checks the vendored glcdfont
against all 41 device-verified glyphs byte for byte.

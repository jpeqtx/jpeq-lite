#!/bin/sh
# Copy the portable stage modules into the Arduino sketch tree.
#
# The stage directories remain the source of truth; JPEQLITE/src/vendor/
# is generated (gitignored) so the Arduino builder, which only compiles
# files inside the sketch folder, can see them.  Re-run after any stage
# module changes.  This script only reads the stage directories.
set -eu
cd "$(dirname "$0")"
ROOT=..
V=JPEQLITE/src/vendor
rm -rf "$V"
mkdir -p "$V/jpeq_lite" "$V/jpeqlite"

# core: dictionary + renderer
cp "$ROOT/core/include/jpeq_lite/dictionary.hpp" "$V/jpeq_lite/"
cp "$ROOT/core/include/jpeq_lite/render.hpp" "$V/jpeq_lite/"
cp "$ROOT/core/src/dictionary.cpp" "$ROOT/core/src/render.cpp" "$V/"
# The one cross-include inside a header: make the generated copy
# self-relative so the Arduino builder needs no extra -I path.
# (Stage original is untouched; host builds use the original.)
sed -i 's|#include "jpeq_lite/dictionary.hpp"|#include "dictionary.hpp"|' \
  "$V/jpeq_lite/render.hpp"

# net: EEW parser/gate, weather state, send queue, source health
cp "$ROOT/net/include/jpeq_lite/eew.h" "$V/jpeq_lite/"
cp "$ROOT/net/include/jpeq_lite/health.h" "$V/jpeq_lite/"
cp "$ROOT/net/include/jpeq_lite/net_config.h" "$V/jpeq_lite/"
cp "$ROOT/net/include/jpeq_lite/send_queue.h" "$V/jpeq_lite/"
cp "$ROOT/net/include/jpeq_lite/transport.h" "$V/jpeq_lite/"
cp "$ROOT/net/include/jpeq_lite/weather_state.h" "$V/jpeq_lite/"
cp "$ROOT/net/include/jpeq_lite/net_render.h" "$V/jpeq_lite/"
cp "$ROOT/net/include/jpeq_lite/cross_key.h" "$V/jpeq_lite/"
cp "$ROOT/net/include/jpeq_lite/net_parse.h" "$V/jpeq_lite/"
cp "$ROOT/net/include/jpeq_lite/dm_query.h" "$V/jpeq_lite/"
cp "$ROOT/net/src/json_min.h" "$V/"
cp "$ROOT/net/src/json_min.cpp" "$ROOT/net/src/eew.cpp" \
   "$ROOT/net/src/weather_state.cpp" "$ROOT/net/src/send_queue.cpp" \
   "$ROOT/net/src/net_render.cpp" "$ROOT/net/src/cross_key.cpp" \
   "$ROOT/net/src/dm_query.cpp" \
   "$ROOT/net/src/net_parse.cpp" "$ROOT/net/src/cross_tables.inc" \
   "$ROOT/net/src/health.cpp" "$V/"
# cross_key.cpp / net_parse.cpp include "jpeq_lite/<name>.h", which
# resolves inside the vendor tree as copied.  cross_tables.inc is
# renamed to .h because the Arduino builder does not copy .inc
# files into the build tree.
mv "$V/cross_tables.inc" "$V/cross_tables_inc.h"
sed -i 's|#include "cross_tables.inc"|#include "cross_tables_inc.h"|' \
  "$V/cross_key.cpp"
# net_render.h includes dictionary/eew/weather_state headers; in the
# vendor layout they sit in the same jpeq_lite/ directory.
sed -i 's|#include "jpeq_lite/dictionary.hpp"|#include "dictionary.hpp"|; s|#include "jpeq_lite/eew.h"|#include "eew.h"|; s|#include "jpeq_lite/weather_state.h"|#include "weather_state.h"|' \
  "$V/jpeq_lite/net_render.h"
# NOTE: net health.cpp and ota health.cpp share a basename; the ota one
# is copied as ota_health.cpp below so both link into one sketch.
mv "$V/health.cpp" "$V/net_health.cpp"

# spresense-link: header-only parser/dedup/arbiter
cp "$ROOT/spresense-link/include/dcr_link.hpp" "$V/"

# ota: manifest, sha256, health gate/quiet/backoff/boot-loop, log, latency
cp "$ROOT/ota/include/jpeqlite/health.hpp" "$V/jpeqlite/"
cp "$ROOT/ota/include/jpeqlite/latency_stats.hpp" "$V/jpeqlite/"
cp "$ROOT/ota/include/jpeqlite/log_ring.hpp" "$V/jpeqlite/"
cp "$ROOT/ota/include/jpeqlite/manifest.hpp" "$V/jpeqlite/"
cp "$ROOT/ota/include/jpeqlite/manifest_sign.hpp" "$V/jpeqlite/"
cp "$ROOT/ota/include/jpeqlite/ota_state.hpp" "$V/jpeqlite/"
# ota_state.hpp sits beside manifest.hpp in the vendor layout.
sed -i 's|#include "jpeqlite/manifest.hpp"|#include "manifest.hpp"|' \
  "$V/jpeqlite/ota_state.hpp"
cp "$ROOT/ota/include/jpeqlite/sha256.hpp" "$V/jpeqlite/"
cp "$ROOT/ota/src/sha256.cpp" "$ROOT/ota/src/manifest.cpp" "$V/"
cp "$ROOT/ota/src/health.cpp" "$V/ota_health.cpp"

echo "vendor modules synced to $V"
find "$V" -type f | sort

#!/bin/sh
# YNGMT requirements test (2026-12-13): upgrade/downgrade transmission,
# first-arrival adoption, duplicate-transmission prohibition.
set -eu
cd "$(dirname "$0")"
ROOT=..
g++ -std=c++17 -Wall -Wextra -Werror -O1 \
  -fsanitize=address,undefined \
  -I"$ROOT/core/include" -I"$ROOT/net/include" -I"$ROOT/net/src" \
  -I"$ROOT/spresense-link/include" \
  -IJPEQLITE/src \
  "$ROOT/core/src/dictionary.cpp" "$ROOT/core/src/render.cpp" \
  "$ROOT/net/src/json_min.cpp" "$ROOT/net/src/eew.cpp" \
  "$ROOT/net/src/weather_state.cpp" "$ROOT/net/src/cross_key.cpp" \
  "$ROOT/net/src/net_render.cpp" "$ROOT/net/src/net_parse.cpp" "$ROOT/net/src/send_queue.cpp" \
  requirements_test.cpp -o /tmp/jpeq_lite_requirements_test
/tmp/jpeq_lite_requirements_test "$ROOT/core/data/dcr_dict.bin"

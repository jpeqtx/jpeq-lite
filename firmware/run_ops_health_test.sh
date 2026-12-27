#!/bin/sh
# Host tests for the 0.2.20 ops-health logic
# (JPEQLITE/src/ops_health.hpp) and the new state_store
# sections.  Output to /tmp.
set -eu
cd "$(dirname "$0")"
ROOT=..
g++ -std=c++17 -Wall -Wextra -Werror -O1 \
  -fsanitize=address,undefined \
  -I"$ROOT/core/include" -I"$ROOT/net/include" -I"$ROOT/net/src" \
  "$ROOT/core/src/dictionary.cpp" "$ROOT/core/src/render.cpp" \
  "$ROOT/net/src/json_min.cpp" "$ROOT/net/src/eew.cpp" \
  "$ROOT/net/src/weather_state.cpp" "$ROOT/net/src/cross_key.cpp" \
  "$ROOT/net/src/net_render.cpp" "$ROOT/net/src/net_parse.cpp" \
  ops_health_test.cpp -o /tmp/jpeq_lite_ops_health_test
/tmp/jpeq_lite_ops_health_test

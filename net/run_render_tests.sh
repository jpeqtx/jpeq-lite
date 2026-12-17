#!/bin/sh
# Host build+test for network-side English rendering (net_render).
# Exact-string regression against Python v4.0 forms; ASan/UBSan.
set -eu
cd "$(dirname "$0")"
ROOT=..
g++ -std=c++17 -Wall -Wextra -Werror -O1 \
  -fsanitize=address,undefined \
  -Iinclude -I"$ROOT/core/include" \
  "$ROOT/core/src/dictionary.cpp" "$ROOT/core/src/render.cpp" \
  src/json_min.cpp src/eew.cpp src/weather_state.cpp src/cross_key.cpp \
  src/net_render.cpp src/net_parse.cpp \
  tests/test_net_render.cpp -o /tmp/jpeq_lite_net_render_tests
/tmp/jpeq_lite_net_render_tests "$ROOT/core/data/jpeq_dict.bin"

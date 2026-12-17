#!/bin/sh
# Host simulation of the EEW processing core (render+guard+split+
# queue+packet build).  Host numbers only; device values come from
# the spare unit's LAT serial lines.
set -eu
cd "$(dirname "$0")"
ROOT=..
g++ -std=c++17 -Wall -Wextra -Werror -O2 \
  -I"$ROOT/core/include" -I"$ROOT/net/include" -I"$ROOT/net/src" \
  -I"$ROOT/ota/include" -I"$ROOT/spresense-link/include" \
  -IJPEQLITE/src \
  "$ROOT/core/src/dictionary.cpp" "$ROOT/core/src/render.cpp" \
  "$ROOT/net/src/json_min.cpp" "$ROOT/net/src/eew.cpp" \
  "$ROOT/net/src/weather_state.cpp" "$ROOT/net/src/net_render.cpp" \
  "$ROOT/net/src/cross_key.cpp" "$ROOT/net/src/net_parse.cpp" \
  "$ROOT/net/src/send_queue.cpp" \
  latency_bench.cpp -o /tmp/jpeq_lite_latency_bench
/tmp/jpeq_lite_latency_bench "$ROOT/core/data/jpeq_dict.bin" 20000

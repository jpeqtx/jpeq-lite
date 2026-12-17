#!/bin/sh
# Combined host build+test: every portable stage module in one binary.
# Does not modify the stage directories; output goes to /tmp.
set -eu
cd "$(dirname "$0")"
ROOT=..
g++ -std=c++17 -Wall -Wextra -Werror -O1 \
  -fsanitize=address,undefined \
  -I"$ROOT/core/include" -I"$ROOT/net/include" -I"$ROOT/net/src" \
  -I"$ROOT/ota/include" -I"$ROOT/spresense-link/include" \
  -IJPEQLITE/src \
  "$ROOT/core/src/dictionary.cpp" "$ROOT/core/src/render.cpp" \
  "$ROOT/net/src/json_min.cpp" "$ROOT/net/src/eew.cpp" \
  "$ROOT/net/src/weather_state.cpp" "$ROOT/net/src/cross_key.cpp" \
  "$ROOT/net/src/net_render.cpp" "$ROOT/net/src/net_parse.cpp" "$ROOT/net/src/send_queue.cpp" \
  "$ROOT/net/src/health.cpp" \
  "$ROOT/ota/src/sha256.cpp" "$ROOT/ota/src/manifest.cpp" \
  "$ROOT/ota/src/health.cpp" \
  host_test.cpp -o /tmp/jpeq_lite_combined_host_test
/tmp/jpeq_lite_combined_host_test \
  "$ROOT/core/data/dcr_dict.bin" "$ROOT/core/data/jpeq_dict.bin"

#!/bin/sh
# Synthetic $DCR1/$QZQSM injection (volcano/ash/J-ALERT test) through
# the host Pipeline with queue inspection only: counts the chunks a
# live injection would send, transmits nothing.  ASan/UBSan.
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
  "$ROOT/net/src/net_render.cpp" "$ROOT/net/src/net_parse.cpp" \
  "$ROOT/net/src/send_queue.cpp" \
  dcr_synthetic_queue_test.cpp -o /tmp/jpeq_lite_dcr_synthetic_queue_test
/tmp/jpeq_lite_dcr_synthetic_queue_test \
  "$ROOT/core/data/dcr_dict.bin" "$ROOT/core/data/jpeq_dict.bin"

#!/bin/sh
# Host tests for group B network parsing (group_b_test.cpp).
# Output to /tmp.
set -eu
cd "$(dirname "$0")"
g++ -std=c++17 -Wall -Wextra -Werror -O1 \
  -fsanitize=address,undefined \
  -I../net/include -I../core/include \
  group_b_test.cpp ../net/src/net_parse.cpp ../net/src/eew.cpp \
  ../net/src/net_render.cpp ../net/src/cross_key.cpp \
  ../net/src/send_queue.cpp ../net/src/json_min.cpp \
  ../core/src/dictionary.cpp ../core/src/render.cpp ../net/src/weather_state.cpp \
  -o /tmp/jpeq_lite_group_b_test
/tmp/jpeq_lite_group_b_test

#!/bin/sh
# Host build+test for JPEQ Lite Stage C input modules (portable C++17).
set -eu
cd "$(dirname "$0")"
g++ -std=c++17 -Wall -Wextra -Werror -O1 \
  -fsanitize=address,undefined \
  -Iinclude -Isrc \
  src/json_min.cpp src/eew.cpp src/weather_state.cpp \
  src/send_queue.cpp src/health.cpp \
  tests/test_main.cpp -o /tmp/jpeq_lite_net_tests
/tmp/jpeq_lite_net_tests

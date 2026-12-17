#!/bin/sh
# Host tests for the send paths (LoRa/MQTT/Discord/SX1262/latency/
# routing/display font).  Portable headers only; output to /tmp.
set -eu
cd "$(dirname "$0")"
g++ -std=c++17 -Wall -Wextra -Werror -O1 \
  -fsanitize=address,undefined \
  -IJPEQLITE/src \
  send_test.cpp -o /tmp/jpeq_lite_send_test
/tmp/jpeq_lite_send_test

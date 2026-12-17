#!/bin/sh
# Host tests for DM readiness policy / relay EEW preemption /
# pacetest scheduling.  Portable headers only; output to /tmp.
set -eu
cd "$(dirname "$0")"
g++ -std=c++17 -Wall -Wextra -Werror -O1 \
  -fsanitize=address,undefined \
  -IJPEQLITE/src \
  dm_relay_pace_test.cpp -o /tmp/jpeq_lite_dm_relay_pace_test
/tmp/jpeq_lite_dm_relay_pace_test

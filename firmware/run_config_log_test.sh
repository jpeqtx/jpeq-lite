#!/bin/sh
# Host tests for runtime config + log persistence core
# (JPEQLITE/src/config/runtime_config.hpp,
#  JPEQLITE/src/log/log_store.hpp).  Output to /tmp.
set -eu
cd "$(dirname "$0")"
g++ -std=c++17 -Wall -Wextra -Werror -O1 \
  -fsanitize=address,undefined \
  config_log_test.cpp -o /tmp/jpeq_lite_config_log_test
/tmp/jpeq_lite_config_log_test

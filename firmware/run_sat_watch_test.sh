#!/bin/sh
# Host tests for the satellite link watch / frame route /
# alive watch headers.  Output to /tmp.
set -eu
cd "$(dirname "$0")"
g++ -std=c++17 -Wall -Wextra -Werror -O1 \
  -fsanitize=address,undefined \
  -I../spresense-link/include \
  sat_watch_test.cpp -o /tmp/jpeq_lite_sat_watch_test
/tmp/jpeq_lite_sat_watch_test

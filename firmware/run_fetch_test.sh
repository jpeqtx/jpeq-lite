#!/bin/sh
# Host test for the pure codec/parser parts of JPEQLITE/src/fetch/.
# Output binary goes to /tmp; nothing in the tree is modified.
set -eu
cd "$(dirname "$0")"
g++ -std=c++17 -Wall -Wextra -Werror -O1 \
  -fsanitize=address,undefined \
  fetch_test.cpp -o /tmp/jpeq_lite_fetch_test
/tmp/jpeq_lite_fetch_test

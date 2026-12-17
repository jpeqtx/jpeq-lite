#!/bin/sh
# Host test for src/fetch/smtp_mail.hpp pure parts.
set -eu
cd "$(dirname "$0")"
g++ -std=c++17 -Wall -Wextra -Werror -O1 \
  -fsanitize=address,undefined \
  smtp_test.cpp -o /tmp/jpeq_lite_smtp_test
/tmp/jpeq_lite_smtp_test

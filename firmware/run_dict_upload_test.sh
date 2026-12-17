#!/bin/sh
# Host tests for the serial dictionary replacement core
# (JPEQLITE/src/dict/dict_upload.hpp).  Output to /tmp.
set -eu
cd "$(dirname "$0")"
g++ -std=c++17 -Wall -Wextra -Werror -O1 \
  -fsanitize=address,undefined \
  dict_upload_test.cpp \
  JPEQLITE/src/vendor/dictionary.cpp \
  JPEQLITE/src/vendor/sha256.cpp \
  -o /tmp/jpeq_lite_dict_upload_test
/tmp/jpeq_lite_dict_upload_test \
  ../core/data/dcr_dict.bin ../core/data/jpeq_dict.bin

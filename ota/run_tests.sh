#!/bin/sh
# Host tests for the portable OTA modules. No Arduino toolchain needed.
set -e
cd "$(dirname "$0")"
g++ -std=c++17 -Wall -Wextra -Werror -O2 -Iinclude \
  src/sha256.cpp src/manifest.cpp src/health.cpp \
  tests/test_ota_modules.cpp -o /tmp/test_ota_modules
/tmp/test_ota_modules
g++ -std=c++17 -Wall -Wextra -Werror -O2 -Iinclude \
  src/sha256.cpp tests/test_manifest_sign.cpp -o /tmp/test_manifest_sign
/tmp/test_manifest_sign

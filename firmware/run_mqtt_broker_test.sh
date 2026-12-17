#!/bin/sh
# Optional live MQTT wire-shape proof against test.mosquitto.org.
# Clearly-test topic, no credentials, no production topic.
set -eu
cd "$(dirname "$0")"
g++ -std=c++17 -Wall -Wextra -Werror -O1 \
  -IJPEQLITE/src \
  mqtt_broker_test.cpp -o /tmp/jpeq_lite_mqtt_broker_test
/tmp/jpeq_lite_mqtt_broker_test

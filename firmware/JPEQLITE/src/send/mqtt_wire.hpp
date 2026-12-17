#pragma once
// mqtt_wire.hpp -- minimal MQTT 3.1.1 publisher encoding (portable).
//
// Mirrors the Python JPEQ MQTT behaviour (MeshtasticMqtt in
// jpeq_tx_yakitama_40.py): QoS 0 publish, keepalive 60 s, clean
// session, username/password from configuration, topic
//   <topic_prefix>2/e/<channel_name>/<gateway node id>
// with a ServiceEnvelope payload (mesh_packet.hpp).  The receiver
// sketch's hand-rolled publisher (DcReportManagerTx.ino, on air
// against the Meshtastic public broker) uses the same CONNECT shape;
// its client id is the "!xxxxxxxx" node id, which is also the
// default here.
//
// This header only encodes/decodes wire bytes.  Socket handling,
// reconnect backoff and keepalive timing live in the sketch's MQTT
// task, which never blocks the LoRa/EEW path: the TX task only
// enqueues finished envelopes.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace jpeq_send {

inline void mqtt_remaining_length(std::vector<uint8_t>& out, size_t len) {
  do {
    uint8_t b = static_cast<uint8_t>(len % 128);
    len /= 128;
    if (len) b |= 0x80;
    out.push_back(b);
  } while (len);
}

inline void mqtt_utf8(std::vector<uint8_t>& out, const std::string& s) {
  out.push_back(static_cast<uint8_t>((s.size() >> 8) & 0xFF));
  out.push_back(static_cast<uint8_t>(s.size() & 0xFF));
  out.insert(out.end(), s.begin(), s.end());
}

// CONNECT.  Username/password are included only when username is
// non-empty (password flag requires the username flag in MQTT).
inline std::vector<uint8_t> mqtt_connect(const std::string& client_id,
                                         const std::string& username,
                                         const std::string& password,
                                         uint16_t keepalive_sec = 60) {
  std::vector<uint8_t> body;
  mqtt_utf8(body, "MQTT");
  body.push_back(0x04);  // protocol level 3.1.1
  uint8_t flags = 0x02;  // clean session
  if (!username.empty()) flags |= 0x80 | 0x40;
  body.push_back(flags);
  body.push_back(static_cast<uint8_t>(keepalive_sec >> 8));
  body.push_back(static_cast<uint8_t>(keepalive_sec & 0xFF));
  mqtt_utf8(body, client_id);
  if (!username.empty()) {
    mqtt_utf8(body, username);
    mqtt_utf8(body, password);
  }
  std::vector<uint8_t> out;
  out.push_back(0x10);
  mqtt_remaining_length(out, body.size());
  out.insert(out.end(), body.begin(), body.end());
  return out;
}

// PUBLISH QoS 0, no retain (Python publish(..., qos=0)).
inline std::vector<uint8_t> mqtt_publish(const std::string& topic,
                                        const uint8_t* payload,
                                        size_t payload_len) {
  std::vector<uint8_t> out;
  out.push_back(0x30);
  mqtt_remaining_length(out, 2 + topic.size() + payload_len);
  mqtt_utf8(out, topic);
  out.insert(out.end(), payload, payload + payload_len);
  return out;
}

inline std::vector<uint8_t> mqtt_pingreq() { return {0xC0, 0x00}; }
inline std::vector<uint8_t> mqtt_disconnect() { return {0xE0, 0x00}; }

// CONNACK is 0x20 0x02 <session-present> <return-code>.  Returns the
// return code, or -1 if the bytes are not a complete CONNACK.
inline int mqtt_connack_rc(const uint8_t* data, size_t len) {
  if (len < 4 || data[0] != 0x20 || data[1] != 0x02) return -1;
  return data[3];
}

// Topic for the envelope uplink: prefix + "2/e/" + channel + "/" + id.
// Python: f"{MQTT_TOPIC_TX}2/e/{LORA_CHANNEL}/{LORA_NODE_ID}" with
// the prefix carrying its trailing slash ("msh/JP/" by default).
inline std::string mqtt_topic(const std::string& prefix,
                              const std::string& channel_name,
                              const std::string& gateway_id) {
  return prefix + "2/e/" + channel_name + "/" + gateway_id;
}

}  // namespace jpeq_send

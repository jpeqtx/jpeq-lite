// mqtt_broker_test.cpp -- OPTIONAL live wire-shape proof for the
// MQTT publisher encoding: connects to a public test broker
// (test.mosquitto.org:1883, no credentials), subscribes to a
// clearly-test topic on one connection, publishes a sample
// ServiceEnvelope (built by the shipped headers) on a second
// connection using the shipped CONNECT/PUBLISH encoding, and
// verifies the payload arrives byte-identical.
//
// This proves the MQTT 3.1.1 wire shape only.  It does NOT prove
// anything about the Meshtastic broker, its credentials, the
// JPEQLITE channel, or on-air LoRa behaviour.  Never point this at
// a production topic; the topic is jpeqlite-test/<random>.
//
// Build & run: firmware/run_mqtt_broker_test.sh
// (needs outbound TCP 1883; failure to connect is reported, not
// treated as a code failure of the encoding itself.)

#include <arpa/inet.h>
#include <netdb.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#include "send/mesh_packet.hpp"
#include "send/mqtt_wire.hpp"

using namespace jpeq_send;

static int connect_tcp(const char* host, int port) {
  addrinfo hints{};
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* res = nullptr;
  if (getaddrinfo(host, std::to_string(port).c_str(), &hints, &res) != 0)
    return -1;
  int fd = -1;
  for (addrinfo* p = res; p; p = p->ai_next) {
    fd = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
    if (fd < 0) continue;
    timeval tv{5, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    if (connect(fd, p->ai_addr, p->ai_addrlen) == 0) break;
    close(fd);
    fd = -1;
  }
  freeaddrinfo(res);
  return fd;
}

static bool write_all(int fd, const std::vector<uint8_t>& data) {
  size_t done = 0;
  while (done < data.size()) {
    ssize_t n = send(fd, data.data() + done, data.size() - done, 0);
    if (n <= 0) return false;
    done += static_cast<size_t>(n);
  }
  return true;
}

static std::vector<uint8_t> read_some(int fd, size_t want) {
  std::vector<uint8_t> out;
  uint8_t buf[1024];
  while (out.size() < want) {
    // Never read past `want`: the next packet's bytes would be
    // consumed here and discarded (forwarded PUBLISH arrived in
    // one segment and its body was lost this way, 2026-12-14).
    size_t chunk = want - out.size();
    if (chunk > sizeof(buf)) chunk = sizeof(buf);
    ssize_t n = recv(fd, buf, chunk, 0);
    if (n <= 0) break;
    out.insert(out.end(), buf, buf + n);
  }
  return out;
}

// SUBSCRIBE is test-only (the device never subscribes in Lite yet;
// Python subscribes for RX, which is future work).
static std::vector<uint8_t> mqtt_subscribe(const std::string& topic) {
  std::vector<uint8_t> body;
  body.push_back(0x00);
  body.push_back(0x01);  // packet id
  mqtt_utf8(body, topic);
  body.push_back(0x00);  // QoS 0
  std::vector<uint8_t> out;
  out.push_back(0x82);
  mqtt_remaining_length(out, body.size());
  out.insert(out.end(), body.begin(), body.end());
  return out;
}

int main() {
  std::random_device rd;
  std::string topic =
      "jpeqlite-test/" + std::to_string(rd() % 1000000000);
  std::printf("broker=test.mosquitto.org:1883 topic=%s\n", topic.c_str());

  // Sample envelope built exactly as the sketch builds it.
  MeshConfig cfg;
  cfg.from_node = 0xa1b2c3d4;
  cfg.channel_name = "JPEQLITE";
  expand_psk("AQ==", cfg.key);  // public key, YNGMT-approved hardcode
  cfg.hash = channel_hash(cfg.channel_name, cfg.key);
  AesEncrypt aes;
  aes.set_key(cfg.key.data(), cfg.key.size());
  auto data = build_data_text("[[TEST]] JPEQLITE mqtt wire test");
  auto packet = build_air_packet(cfg, aes, 0xFFFFFFFFu, 0x01020304u,
                                 false, data);
  auto envelope = build_envelope(cfg, 0xFFFFFFFFu, 0x01020304u,
                                 packet.data() + 16, packet.size() - 16,
                                 "!a1b2c3d4");
  std::printf("envelope=%zu bytes\n", envelope.size());

  int sub = connect_tcp("test.mosquitto.org", 1883);
  if (sub < 0) {
    std::printf("RESULT: cannot connect (network egress?), "
                "wire shape unproven live\n");
    return 2;
  }
  if (!write_all(sub, mqtt_connect("jpeqlite-test-sub", "", "", 60))) {
    std::printf("RESULT: subscriber CONNECT write failed\n");
    return 1;
  }
  auto connack = read_some(sub, 4);
  if (mqtt_connack_rc(connack.data(), connack.size()) != 0) {
    std::printf("RESULT: subscriber CONNACK rc=%d\n",
                mqtt_connack_rc(connack.data(), connack.size()));
    return 1;
  }
  if (!write_all(sub, mqtt_subscribe(topic))) {
    std::printf("RESULT: SUBSCRIBE write failed\n");
    return 1;
  }
  auto suback = read_some(sub, 5);
  if (suback.size() < 5 || suback[0] != 0x90) {
    std::printf("RESULT: no SUBACK\n");
    return 1;
  }
  std::printf("subscribed\n");

  int pub = connect_tcp("test.mosquitto.org", 1883);
  if (pub < 0) {
    std::printf("RESULT: publisher cannot connect\n");
    return 1;
  }
  // Device-form CONNECT: client id = gateway id, no credentials here
  // (test broker); the credential fields are host-tested byte-exact.
  if (!write_all(pub, mqtt_connect("!a1b2c3d4", "", "", 60))) return 1;
  connack = read_some(pub, 4);
  if (mqtt_connack_rc(connack.data(), connack.size()) != 0) {
    std::printf("RESULT: publisher CONNACK rc=%d\n",
                mqtt_connack_rc(connack.data(), connack.size()));
    return 1;
  }
  if (!write_all(pub, mqtt_publish(topic, envelope.data(),
                                   envelope.size()))) {
    std::printf("RESULT: PUBLISH write failed\n");
    return 1;
  }
  if (!write_all(pub, mqtt_pingreq())) return 1;
  auto pingresp = read_some(pub, 2);
  std::printf("pingresp=%s\n",
              pingresp.size() == 2 && pingresp[0] == 0xD0 ? "ok" : "NG");

  // Read the forwarded PUBLISH on the subscriber.
  auto head = read_some(sub, 2);
  if (head.size() < 2 || head[0] != 0x30) {
    std::printf("RESULT: no forwarded PUBLISH\n");
    return 1;
  }
  size_t remaining = head[1];
  size_t header_len = 2;
  if (remaining & 0x80) {
    auto more = read_some(sub, 1);
    if (more.empty()) return 1;
    remaining = (remaining & 0x7F) | (more[0] << 7);
    header_len = 3;
  }
  auto body = read_some(sub, remaining);
  if (body.size() != remaining) {
    std::printf("RESULT: short forwarded packet %zu/%zu\n", body.size(),
                remaining);
    return 1;
  }
  size_t topic_len = (body[0] << 8) | body[1];
  std::string got_topic(reinterpret_cast<char*>(body.data() + 2),
                        topic_len);
  std::vector<uint8_t> got_payload(body.begin() + 2 + topic_len,
                                   body.end());
  bool match = got_topic == topic && got_payload == envelope;
  std::printf("forwarded topic=%s payload=%zu bytes match=%s\n",
              got_topic.c_str(), got_payload.size(),
              match ? "YES" : "NO");
  write_all(pub, mqtt_disconnect());
  write_all(sub, mqtt_disconnect());
  close(pub);
  close(sub);
  std::printf("RESULT: %s\n", match ? "PASS" : "FAIL");
  (void)header_len;
  return match ? 0 : 1;
}

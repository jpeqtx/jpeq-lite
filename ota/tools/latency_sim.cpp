// Host simulation of the EEW processing path (parse -> dictionary lookup
// -> render -> packet build), to size the algorithmic cost before device
// measurement exists. This measures THIS host CPU, not an ESP32-S3.
// The Python twin (latency_sim.py) does the equivalent work so the two
// implementations' processing cost can be compared on equal terms.
// Network arrival, TLS, LoRa channel access and airtime are excluded by
// design; the measurement plan in the design doc covers those on device.
#include <chrono>
#include <cstdio>
#include <string>
#include <unordered_map>

#include "jpeqlite/latency_stats.hpp"

using namespace jpeqlite;

// Synthetic EEW frame, shaped like a JSON WebSocket payload.
static const char* kFrame =
    "{\"type\":\"eew\",\"event_id\":\"20261213055200\",\"serial\":3,"
    "\"is_final\":false,\"is_cancel\":false,\"origin_time\":\"05:51:58\","
    "\"hypocenter_code\":350,\"hypocenter_name\":\"Chiba-ken Toho-oki\","
    "\"magnitude\":6.1,\"depth_km\":40,\"max_intensity\":\"5+\","
    "\"areas\":[{\"code\":120,\"name\":\"Chiba-ken Hokuto-bu\","
    "\"intensity\":\"5+\"},{\"code\":121,\"name\":\"Chiba-ken Nanbu\","
    "\"intensity\":\"5-\"},{\"code\":130,\"name\":\"Ibaraki-ken Nanbu\","
    "\"intensity\":\"4\"}]}";

static bool extract_str(const std::string& s, const char* key, std::string& out) {
  std::string pat = std::string("\"") + key + "\":\"";
  size_t p = s.find(pat);
  if (p == std::string::npos) return false;
  p += pat.size();
  size_t e = s.find('"', p);
  if (e == std::string::npos) return false;
  out = s.substr(p, e - p);
  return true;
}
static bool extract_num(const std::string& s, const char* key, double& out) {
  std::string pat = std::string("\"") + key + "\":";
  size_t p = s.find(pat);
  if (p == std::string::npos) return false;
  out = std::stod(s.substr(p + pat.size()));
  return true;
}

int main() {
  // Dictionary stand-in: 5,000 entries, same order as dcr_dict.json.
  std::unordered_map<int, std::string> dict;
  for (int i = 0; i < 5000; ++i)
    dict[i] = "Area-name-number-" + std::to_string(i);
  dict[350] = "Off the east coast of Chiba Prefecture";
  dict[120] = "Northeastern Chiba Prefecture";
  dict[121] = "Southern Chiba Prefecture";
  dict[130] = "Southern Ibaraki Prefecture";

  const int kIterations = 20000;
  LatencyStats stats;
  size_t total_bytes = 0;
  for (int i = 0; i < kIterations; ++i) {
    auto t0 = std::chrono::steady_clock::now();
    std::string frame = kFrame;  // frame copy, as from the WS receive buffer
    std::string event_id, origin, max_intensity;
    double serial = 0, magnitude = 0, depth = 0, hypo_code = 0;
    extract_str(frame, "event_id", event_id);
    extract_str(frame, "origin_time", origin);
    extract_str(frame, "max_intensity", max_intensity);
    extract_num(frame, "serial", serial);
    extract_num(frame, "magnitude", magnitude);
    extract_num(frame, "depth_km", depth);
    extract_num(frame, "hypocenter_code", hypo_code);
    // Render in current JPEQ syntax (fixed template + dictionary).
    char buf[512];
    int n = std::snprintf(
        buf, sizeof(buf),
        "[[EEW]] #%d %s M%.1f depth %dkm max %s / %s %s %s",
        int(serial), dict[int(hypo_code)].c_str(), magnitude, int(depth),
        max_intensity.c_str(), dict[120].c_str(), dict[121].c_str(),
        dict[130].c_str());
    // Packet build: header + payload capped at 200 bytes, as for LoRa.
    std::string packet;
    packet.reserve(200);
    packet.append("\x01\x02", 2);
    packet.append(buf, size_t(n) > 198 ? 198 : size_t(n));
    auto t1 = std::chrono::steady_clock::now();
    total_bytes += packet.size();
    stats.add_us(uint32_t(
        std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0)
            .count()));
  }
  std::printf("C++ host sim: n=%zu median=%uus p95=%uus p99=%uus max=%uus "
              "mean=%.1fus (packet bytes total %zu)\n",
              stats.count(), stats.median_us(), stats.p95_us(),
              stats.p99_us(), stats.max_us(), stats.mean_us(), total_bytes);
  return 0;
}

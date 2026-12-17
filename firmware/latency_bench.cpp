// latency_bench.cpp -- host simulation of the EEW processing path:
// render (dictionary + templates) -> final guard -> 200-byte split
// -> priority queue -> pop -> Meshtastic packet build (Data protobuf
// + AES-CTR + header) -> MQTT envelope build.  This is the T1->T4
// processing core excluding task wakeup, CAD and SPI transfer,
// which only the spare unit can measure (LAT lines on serial).
//
// Host numbers only (this VM), not ESP32-S3 numbers.  The Python
// comparison method is documented in src/send/latency.hpp.
//
// Build & run: firmware/run_latency_bench.sh
// Arguments: <jpeq_dict.bin> [iterations]

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <vector>

#include "jpeq_lite/dictionary.hpp"
#include "jpeq_lite/eew.h"
#include "jpeq_lite/net_render.h"
#include "jpeqlite/latency_stats.hpp"
#include "pipeline.hpp"
#include "send/mesh_packet.hpp"

int main(int argc, char** argv) {
  if (argc < 2) {
    std::printf("usage: %s <jpeq_dict.bin> [iterations]\n", argv[0]);
    return 2;
  }
  const int iters = argc > 2 ? std::atoi(argv[2]) : 20000;
  std::ifstream in(argv[1], std::ios::binary);
  std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)),
                             std::istreambuf_iterator<char>());
  jpeq_lite::Dictionary dict;
  std::string err;
  if (!dict.load(bytes.data(), bytes.size(), true, &err)) {
    std::printf("dictionary load failed: %s\n", err.c_str());
    return 1;
  }
  jpeq_lite_integration::Pipeline pipeline(nullptr, &dict);

  jpeq_lite::EewEvent ev;
  ev.code = 562;
  ev.eventId = "bench";
  ev.serial = 1;
  ev.hypocenterName = "千葉県北東部";
  ev.magnitude = 6.1;
  ev.depthKm = 40;
  ev.latitude = 35.6;
  ev.longitude = 140.1;
  ev.originTimeDisplay = "2026/12/13 05:52";
  ev.maxScale = 50;
  ev.areas = {{"千葉県", 50, 50}, {"茨城県", 45, 45}, {"東京都", 40, 40}};
  jpeq_lite::RenderOptions opt;
  opt.include_map_url = true;

  jpeq_send::MeshConfig cfg;
  cfg.from_node = 0xa1b2c3d4;
  cfg.channel_name = "JPEQLITE";
  jpeq_send::expand_psk("AQ==", cfg.key);
  cfg.hash = jpeq_send::channel_hash(cfg.channel_name, cfg.key);
  jpeq_send::AesEncrypt aes;
  aes.set_key(cfg.key.data(), cfg.key.size());

  // Warm-up + show the rendered form once.
  auto first = pipeline.offer_network_eew(ev, opt, 1765600000);
  std::printf("warm-up offer result=%d queue=%zu\n",
              static_cast<int>(first), pipeline.queue_size());
  size_t sink = 0;
  while (auto item = pipeline.pop()) {
    std::printf("chunk prio=%d: %s\n", item->priority,
                item->text.c_str());
    sink += item->text.size();
  }

  jpeqlite::LatencyStats render_queue, packet_build, total;
  for (int i = 0; i < iters; ++i) {
    auto t0 = std::chrono::steady_clock::now();
    pipeline.offer_network_eew(ev, opt, 1765600000 + i);
    auto t1 = std::chrono::steady_clock::now();
    auto item = pipeline.pop();
    // Drain any extra chunks (map URL line) outside the timed core
    // of the first chunk, but count them in sink.
    std::vector<jpeq_lite::SendItem> extra;
    while (auto more = pipeline.pop()) extra.push_back(*more);
    auto data = jpeq_send::build_data_text(item ? item->text : "");
    auto packet = jpeq_send::build_air_packet(
        cfg, aes, 0xFFFFFFFFu, static_cast<uint32_t>(i + 1), false, data);
    auto envelope = jpeq_send::build_envelope(
        cfg, 0xFFFFFFFFu, static_cast<uint32_t>(i + 1),
        packet.data() + 16, packet.size() - 16, "!a1b2c3d4");
    auto t2 = std::chrono::steady_clock::now();
    sink += packet.size() + envelope.size() + extra.size();
    auto us = [](std::chrono::steady_clock::time_point a,
                 std::chrono::steady_clock::time_point b) {
      return static_cast<uint32_t>(
          std::chrono::duration<double, std::micro>(b - a).count());
    };
    render_queue.add_us(us(t0, t1));
    packet_build.add_us(us(t1, t2));
    total.add_us(us(t0, t2));
  }
  std::printf(
      "EEW host sim (%d iters, sink=%zu)\n"
      "  render+guard+split+queue : median %lu us p95 %lu us max %lu us\n"
      "  pop+packet+envelope      : median %lu us p95 %lu us max %lu us\n"
      "  total processing core    : median %lu us p95 %lu us max %lu us\n",
      iters, sink, (unsigned long)render_queue.median_us(),
      (unsigned long)render_queue.p95_us(),
      (unsigned long)render_queue.max_us(),
      (unsigned long)packet_build.median_us(),
      (unsigned long)packet_build.p95_us(),
      (unsigned long)packet_build.max_us(),
      (unsigned long)total.median_us(), (unsigned long)total.p95_us(),
      (unsigned long)total.max_us());
  return 0;
}

// Host micro-benchmark of the EEW rendering path:
// dictionary lookups + template + final Japanese-leak guard.
// Usage: bench_eew <dcr_dict.bin> [iterations]
// Host numbers only -- ESP32-S3 on-device latency is unverified
// until measured on hardware; this bounds the algorithmic cost and
// compares against the Python reference on the same host.

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <vector>

#include "jpeq_lite/dictionary.hpp"
#include "jpeq_lite/render.hpp"

using namespace jpeq_lite;

int main(int argc, char** argv) {
  if (argc < 2) {
    std::printf("usage: %s <dcr_dict.bin> [iterations]\n", argv[0]);
    return 2;
  }
  const int iters = argc > 2 ? std::atoi(argv[2]) : 200000;
  std::ifstream in(argv[1], std::ios::binary);
  std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)),
                             std::istreambuf_iterator<char>());
  Dictionary dict;
  std::string err;
  if (!dict.load(bytes.data(), bytes.size(), true, &err)) {
    std::printf("dictionary load failed: %s\n", err.c_str());
    return 1;
  }
  Renderer r(&dict);
  Spec s;  // DC1-EEW regression example
  s.kind = "mt43_eew"; s.rc = 1; s.dc = 1; s.it = 0;
  s.time = "2026/12/13 05:35"; s.epicenter = 906; s.magnitude = 6.5;
  s.depth_km = 40; s.intensity_upper = 7;
  s.regions = {57, 58}; s.has_regions = true; s.notice = 201;

  auto lines = r.render(s);
  for (auto& l : lines) std::printf("%s\n", l.c_str());

  size_t sink = 0;
  auto t0 = std::chrono::steady_clock::now();
  for (int i = 0; i < iters; ++i) {
    auto out = r.render(s);
    for (auto& l : out) sink += guard_english_text(l).size();
  }
  auto t1 = std::chrono::steady_clock::now();
  double us = std::chrono::duration<double, std::micro>(t1 - t0).count();
  std::printf("EEW render+guard: %d iters, %.3f us/op (sink=%zu)\n",
              iters, us / iters, sink);

  // Raw lookup cost (epicenter section, binary search over 5104).
  t0 = std::chrono::steady_clock::now();
  for (int i = 0; i < iters; ++i) {
    auto e = dict.find("epicenter", int64_t(906));
    sink += e ? e->en.size() : 0;
  }
  t1 = std::chrono::steady_clock::now();
  us = std::chrono::duration<double, std::micro>(t1 - t0).count();
  std::printf("dictionary lookup: %d iters, %.3f us/op (sink=%zu)\n",
              iters, us / iters, sink);
  return 0;
}

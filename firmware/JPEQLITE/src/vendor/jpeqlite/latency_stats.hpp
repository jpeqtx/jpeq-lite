// Latency sample statistics for the EEW path measurement plan.
// Portable C++17. Percentiles use the nearest-rank method so the device
// and the Python-side comparison compute identical numbers from samples.
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace jpeqlite {

class LatencyStats {
 public:
  void add_us(uint32_t us) { samples_.push_back(us); }
  size_t count() const { return samples_.size(); }
  void clear() { samples_.clear(); }

  uint32_t min_us() const {
    return samples_.empty() ? 0 : *std::min_element(samples_.begin(), samples_.end());
  }
  uint32_t max_us() const {
    return samples_.empty() ? 0 : *std::max_element(samples_.begin(), samples_.end());
  }
  double mean_us() const {
    if (samples_.empty()) return 0.0;
    uint64_t sum = 0;
    for (uint32_t s : samples_) sum += s;
    return static_cast<double>(sum) / static_cast<double>(samples_.size());
  }
  // p in (0, 100]. Nearest-rank: rank = ceil(p/100 * n), 1-based.
  uint32_t percentile_us(double p) const {
    if (samples_.empty()) return 0;
    std::vector<uint32_t> sorted = samples_;
    std::sort(sorted.begin(), sorted.end());
    double rank = (p / 100.0) * static_cast<double>(sorted.size());
    size_t idx = static_cast<size_t>(rank);
    if (static_cast<double>(idx) < rank) ++idx;  // ceil
    if (idx == 0) idx = 1;
    if (idx > sorted.size()) idx = sorted.size();
    return sorted[idx - 1];
  }
  uint32_t median_us() const { return percentile_us(50.0); }
  uint32_t p95_us() const { return percentile_us(95.0); }
  uint32_t p99_us() const { return percentile_us(99.0); }

 private:
  std::vector<uint32_t> samples_;
};

// Non-inferiority check for the acceptance criterion "Lite must not be
// slower than Python JPEQ". Margin is a decision point; 0 means strict.
struct LatencyVerdict {
  bool median_ok;
  bool p95_ok;
  bool overall_ok;
};
inline LatencyVerdict compare_latency(const LatencyStats& lite,
                                      const LatencyStats& python,
                                      uint32_t margin_us) {
  LatencyVerdict v;
  v.median_ok = lite.median_us() <= python.median_us() + margin_us;
  v.p95_ok = lite.p95_us() <= python.p95_us() + margin_us;
  v.overall_ok = v.median_ok && v.p95_ok;
  return v;
}

}  // namespace jpeqlite

#pragma once
// latency.hpp -- EEW/J-ALERT latency instrumentation (portable).
//
// Time points (task definition, reconciled with
// ota/ota-design-esp32-v0.1.md section 9.1):
//   T0  receive complete (WebSocket frame / $DCR1 UDP packet read)
//   T1  parse done          (ota design T1)
//   T2  render+guard+split done (ota design T2)
//   TQ  queued in the priority send queue (ota design T3)
//   T3  send task picked the chunk
//   T4  SX1262 SetTx issued over SPI (ota design T4; main metric
//       endpoint -- the radio starts from here)
//   T5  DIO1 TxDone (airtime end; reference only)
// Main metric: T0->T4.  CAD/channel-wait inside T3->T4 is recorded
// separately (cad_us) and T0->T4 excluding CAD is also reported, per
// the ota design (channel wait excluded from the main metric but
// always recorded).
//
// Where a stage cannot be split without editing the pipeline (the
// satellite offer_* call does parse+render+guard+split+queue in one
// call), T1/T2/TQ collapse to the offer return time and the log
// shows the combined span in T0->T1.  The network EEW path can stamp
// T1 (after EewGate) and T2 (after renderEew) separately; the hook
// in the sketch does so.
//
// Python-side comparison (same definitions, ota design 9.1/9.2):
//   P0 WebSocket receive complete -> P1 parse done -> P2 render done
//   -> P3 send API call -> P4 serial write complete, recorded with
//   time.perf_counter_ns() in a replica environment (never on the
//   production host), same injected payload set, >=100 runs each
//   after warm-up, median/p95/p99 by nearest rank (LatencyStats).
//   Compare T0->T4 against P0->P4; second layer: preamble detection
//   at a third receiver for both radios.
//
// Timestamps are micros() (uint64 in the sketch via esp_timer).
// A zero timestamp means "not stamped"; diffs print -1 then.

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>

namespace jpeq_send {

enum class LatencyKind : uint8_t { kEew = 0, kJalert = 1, kTest = 2 };

struct LatencyRecord {
  uint32_t seq = 0;
  LatencyKind kind = LatencyKind::kEew;
  uint64_t t0 = 0, t1 = 0, t2 = 0, tq = 0, t3 = 0, t4 = 0, t5 = 0;
  uint32_t cad_us = 0;      // channel-busy wait inside T3->T4
  uint32_t packet_id = 0;
  bool complete = false;    // T4 stamped
};

inline const char* latency_kind_name(LatencyKind k) {
  switch (k) {
    case LatencyKind::kJalert: return "JALERT";
    case LatencyKind::kTest: return "TEST";
    default: return "EEW";
  }
}

inline int64_t lat_diff_us(uint64_t from, uint64_t to) {
  if (from == 0 || to == 0 || to < from) return -1;
  return static_cast<int64_t>(to - from);
}

// One paste-able serial line per urgent report, e.g.
// LAT seq=3 kind=EEW t0_t1_us=812 t1_t2_us=0 t2_tq_us=0 tq_t3_us=4210
//     t3_t4_us=35120 cad_us=33000 t0_t4_us=40142 t0_t4_nocad_us=7142
//     t4_t5_us=1911000 id=0a1b2c3d
inline std::string format_latency(const LatencyRecord& r) {
  int64_t t0t4 = lat_diff_us(r.t0, r.t4);
  int64_t nocad = t0t4 < 0 ? -1 : t0t4 - static_cast<int64_t>(r.cad_us);
  char buf[320];
  std::snprintf(
      buf, sizeof(buf),
      "LAT seq=%lu kind=%s t0_t1_us=%lld t1_t2_us=%lld t2_tq_us=%lld "
      "tq_t3_us=%lld t3_t4_us=%lld cad_us=%lu t0_t4_us=%lld "
      "t0_t4_nocad_us=%lld t4_t5_us=%lld id=%08lx",
      static_cast<unsigned long>(r.seq), latency_kind_name(r.kind),
      static_cast<long long>(lat_diff_us(r.t0, r.t1)),
      static_cast<long long>(lat_diff_us(r.t1, r.t2)),
      static_cast<long long>(lat_diff_us(r.t2, r.tq)),
      static_cast<long long>(lat_diff_us(r.tq, r.t3)),
      static_cast<long long>(lat_diff_us(r.t3, r.t4)),
      static_cast<unsigned long>(r.cad_us),
      static_cast<long long>(t0t4), static_cast<long long>(nocad),
      static_cast<long long>(lat_diff_us(r.t4, r.t5)),
      static_cast<unsigned long>(r.packet_id));
  return buf;
}

// Fixed ring of the most recent records (device RAM, no flash writes
// on the EEW path).  Not internally locked; the sketch guards it.
template <size_t N = 64>
class LatencyRing {
 public:
  void push(const LatencyRecord& r) {
    ring_[head_] = r;
    head_ = (head_ + 1) % N;
    if (count_ < N) ++count_;
  }
  size_t size() const { return count_; }
  // Oldest first.
  const LatencyRecord& at(size_t i) const {
    size_t start = (head_ + N - count_) % N;
    return ring_[(start + i) % N];
  }
  void clear() { head_ = 0; count_ = 0; }

 private:
  LatencyRecord ring_[N];
  size_t head_ = 0;
  size_t count_ = 0;
};

}  // namespace jpeq_send

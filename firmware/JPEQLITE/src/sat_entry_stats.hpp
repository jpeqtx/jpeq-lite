// sat_entry_stats.hpp -- satellite entry classification counters
// (2026-12-25, 0.2.19).
//
// Why: a reception blank could not be split into "nothing
// arrived", "arrived but null", "arrived but anomalous",
// "training/test", "duplicate", "held for marine aggregation"
// and "dropped at a full queue" from the log alone.  These are
// fixed-size counters only; strings are built on demand
// (serial `satstat`, the 10-minute health line), never per
// frame, and nothing is posted to LoRa.
//
// Counters are updated from the satellite RX task (entry) and
// the EEW/router tasks (offer result), so each counter is an
// atomic increment; readers take a relaxed snapshot.  A torn
// snapshot across counters is acceptable for diagnosis and is
// far cheaper than a mutex on the urgent path.
#pragma once

#include <atomic>
#include <cstdint>

#if __has_include("dcr_link.hpp")
#include "dcr_link.hpp"         // host build (-I spresense-link/include)
#else
#include "vendor/dcr_link.hpp"  // Arduino sketch layout (sync_modules.sh)
#endif

namespace jpeqlite_sat {

struct SatEntryStats {
  std::atomic<uint32_t> rx_mt43{0};
  std::atomic<uint32_t> rx_mt44{0};
  std::atomic<uint32_t> rx_mt63_null{0};   // L1S link heartbeat
  std::atomic<uint32_t> rx_other_mt{0};
  std::atomic<uint32_t> null_mt44{0};      // empty DCX, queue-excluded
  std::atomic<uint32_t> rejected_line{0};  // parseLine failure
  std::atomic<uint32_t> housekeeping{0};   // receiver-alive lines
  std::atomic<uint32_t> training_test{0};  // Rc=7 / MT44 test markers
  // Classification anomaly: counted, never rejected (fail
  // open -- an anomalous emergency frame is still sent).
  // MT43 Rc=0 or an unknown Dc, MT44 that does not decode.
  std::atomic<uint32_t> classification_anomaly{0};
  std::atomic<uint32_t> queued_urgent{0};  // into EEW/alert queue
  std::atomic<uint32_t> queued_normal{0};  // into router queue
  std::atomic<uint32_t> overflow_urgent{0};  // urgent kept via normal q
  std::atomic<uint32_t> evict_normal{0};
  std::atomic<uint32_t> evict_urgent{0};
  std::atomic<uint32_t> drop_normal_full{0};
  // Offer-result side (EEW/router tasks).
  std::atomic<uint32_t> offer_queued{0};
  std::atomic<uint32_t> offer_duplicate{0};    // exact retransmission
  std::atomic<uint32_t> offer_suppressed{0};   // arbiter / unchanged
  std::atomic<uint32_t> offer_buffered{0};     // marine 120 s hold
  std::atomic<uint32_t> offer_nothing{0};      // queue drop / oversize
  std::atomic<uint32_t> offer_unknown{0};
  std::atomic<uint32_t> offer_below_threshold{0};
  std::atomic<uint32_t> offer_disabled{0};
  std::atomic<uint32_t> marine_flush_queued{0};  // chunks, at flush
  std::atomic<uint32_t> alloc_fail{0};  // bad_alloc contained, task kept
  std::atomic<int32_t> last_svid{-1};
  std::atomic<int32_t> last_mt{-1};

  void note_frame(const dcr::Frame& frame) {
    last_svid.store(frame.svid, std::memory_order_relaxed);
    last_mt.store(frame.mt, std::memory_order_relaxed);
    if (frame.mt == 43) {
      rx_mt43.fetch_add(1, std::memory_order_relaxed);
      // Bit reads only: decodeMt43 allocates its site vector,
      // and this runs per received frame in the RX task.
      const int rc = dcr::gi(frame.raw, 14, 3);
      const int dc = dcr::gi(frame.raw, 17, 4);
      if (rc == 7)
        training_test.fetch_add(1, std::memory_order_relaxed);
      const bool known_dc = dc == 1 || dc == 2 || dc == 3 ||
                            dc == 4 || dc == 5 || dc == 6 ||
                            dc == 8 || dc == 9 || dc == 10 ||
                            dc == 11 || dc == 12 || dc == 14;
      if (rc == 0 || !known_dc)
        classification_anomaly.fetch_add(1, std::memory_order_relaxed);
    } else if (frame.mt == 44) {
      rx_mt44.fetch_add(1, std::memory_order_relaxed);
      dcr::Mt44 m;
      if (!dcr::decodeMt44(frame.raw, m)) {
        classification_anomaly.fetch_add(1, std::memory_order_relaxed);
        return;
      }
      if (m.empty || (m.a1 == 0 && m.a3 == 0 && m.a4 == 0))
        null_mt44.fetch_add(1, std::memory_order_relaxed);
      else if (m.test)
        training_test.fetch_add(1, std::memory_order_relaxed);
    } else if (frame.mt == 63) {
      rx_mt63_null.fetch_add(1, std::memory_order_relaxed);
    } else {
      rx_other_mt.fetch_add(1, std::memory_order_relaxed);
    }
  }
};

inline uint32_t load_relaxed(const std::atomic<uint32_t>& v) {
  return v.load(std::memory_order_relaxed);
}

}  // namespace jpeqlite_sat

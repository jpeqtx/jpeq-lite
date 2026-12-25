// sat_frame_route.hpp -- satellite frame routing before the
// pipeline: which frames enter the urgent queue, which enter the
// normal queue, and which must not enter either queue.
//
// L-ALERT (MT44 providers 1 and 4) and J-ALERT (providers 2 and
// 3) both belong in the urgent queue.  Provider 1 was previously
// classified as normal here even though the pipeline gave it
// priority 1, so a real L-ALERT could wait behind, or be dropped
// with, ordinary satellite traffic.
//
// Empty/null MT44 frames carry no report.  They still prove the
// receiver is tracking, but queueing them lets content-free
// frames occupy the normal queue and displace real reports.
#pragma once

#if __has_include("dcr_link.hpp")
#include "dcr_link.hpp"         // host build (-I spresense-link/include)
#else
#include "vendor/dcr_link.hpp"  // Arduino sketch layout (sync_modules.sh)
#endif

namespace jpeqlite_sat {

enum class SatFrameRoute {
  kDropEmptyMt44,
  kNormal,
  kEew,
  kAlert,  // J-ALERT or L-ALERT
};

inline SatFrameRoute classify_sat_frame(const dcr::Frame& frame) {
  if (frame.mt == 44) {
    dcr::Mt44 m;
    if (!dcr::decodeMt44(frame.raw, m)) return SatFrameRoute::kNormal;
    if (m.empty || (m.a1 == 0 && m.a3 == 0 && m.a4 == 0))
      return SatFrameRoute::kDropEmptyMt44;
    if (m.a2 == 111 && m.a3 >= 1 && m.a3 <= 4)
      return SatFrameRoute::kAlert;
    return SatFrameRoute::kNormal;
  }
  if (frame.mt == 43 && dcr::gi(frame.raw, 17, 4) == 1)
    return SatFrameRoute::kEew;
  return SatFrameRoute::kNormal;
}

inline uint8_t sat_frame_urgent_kind(SatFrameRoute route) {
  if (route == SatFrameRoute::kAlert) return 2;
  if (route == SatFrameRoute::kEew) return 1;
  return 0;
}

// Queue depths (2026-12-25): the urgent queue grew 8 -> 24.
// One SatLine is 176 bytes (160 text + 8 stamp + kind + padding),
// so 16 more slots cost 2,816 bytes of internal RAM plus queue
// bookkeeping -- accepted against the measured free heap, and
// the reason the normal queue stays at 16.
inline constexpr int kSatUrgentQueueDepth = 24;
inline constexpr int kSatNormalQueueDepth = 16;
inline constexpr int kSatLineBytes = 176;

// What to do when a satellite frame arrives at full queues.
// An urgent frame (Dc1 EEW, J/L-ALERT) is never dropped while
// any normal frame can be sacrificed: it overflows into the
// normal queue, evicting the oldest normal frame first when
// that queue is also full.  Only when both queues hold nothing
// but urgent frames does the oldest urgent frame go, so the
// newest emergency information is the one kept.  A normal
// frame at a full normal queue is dropped (the satellite
// repeats ordinary reports; the drop is logged with its kind).
enum class SatQueueAction {
  kUrgentQueue,          // urgent frame, urgent queue has room
  kNormalQueue,          // normal frame, normal queue has room
  kOverflowToNormal,     // urgent overflow, normal queue has room
  kEvictNormalOverflow,  // urgent overflow, evict oldest normal
  kEvictOldestUrgent,    // both full of urgent: evict oldest urgent
  kDropIncomingNormal,   // normal frame, normal queue full
};

inline SatQueueAction sat_queue_action(bool incoming_urgent,
                                        bool urgent_full,
                                        bool normal_full,
                                        bool normal_has_normal) {
  if (!incoming_urgent)
    return normal_full ? SatQueueAction::kDropIncomingNormal
                       : SatQueueAction::kNormalQueue;
  if (!urgent_full) return SatQueueAction::kUrgentQueue;
  if (!normal_full) return SatQueueAction::kOverflowToNormal;
  if (normal_has_normal)
    return SatQueueAction::kEvictNormalOverflow;
  return SatQueueAction::kEvictOldestUrgent;
}

// Raw-frame log gate: log each distinct MT43/MT44 frame once so
// a telegram can be audited bit-by-bit afterwards (2026-12-20:
// the Vn=0 / marine code 1024 MT43 frame left no raw record).
// MT43 and MT44 keep separate seen sets so the two never mask
// each other.  The hash masks the status bits (SDMT/SDM churn)
// exactly as the previous MT44-only log did, so repeated
// broadcasts of the same telegram do not fill the log.
class RawFrameLogGate {
 public:
  // True exactly once per distinct frame (per message type).
  bool first_sighting(const dcr::Frame& frame) {
    if (frame.mt != 43 && frame.mt != 44) return false;
    uint32_t hash = 2166136261u;
    for (size_t i = 0; i < frame.raw.size(); ++i) {
      uint8_t b = frame.raw[i];
      if (frame.mt == 44) {
        // MT44: SD (SDMT/SDM, bits 14-23) is transmission
        // status churn; mask it so the same alert in status
        // form does not log again.
        if (i == 1) b &= 0xFC;
        if (i == 2) b = 0;
      } else {
        // MT43: byte 2 carries Rc/Dc/announcement-time bits --
        // real content.  The shared MT44 mask zeroed it, so
        // MT43 frames differing only there collided and the
        // later raw frame was never logged (2026-12-22
        // audit).  Only the per-transmission counter (byte 27
        // low 2 bits + byte 28, as exactKey masks) is churn.
        if (i == 27) b &= 0xFC;
        if (i == 28) b = 0;
      }
      hash ^= b;
      hash *= 16777619u;
    }
    Seen& seen = (frame.mt == 43) ? seen43_ : seen44_;
    for (size_t i = 0; i < seen.n; ++i)
      if (seen.hash[i] == hash) return false;
    seen.hash[seen.n++ % 64] = hash;
    return true;
  }

 private:
  struct Seen {
    uint32_t hash[64] = {0};
    size_t n = 0;
  };
  Seen seen43_;
  Seen seen44_;
};

}  // namespace jpeqlite_sat

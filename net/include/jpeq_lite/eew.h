// EEW message parsing + gating, mirroring handle_eew /
// wolfx_to_internal_eew in jpeq_tx_yakitama_40.py (lines 1728-2054).
// Portable C++17, no Arduino dependency. Input is one JSON text frame.
#pragma once

#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <vector>

namespace jpeq_lite {

enum class EewSource { kP2pQuake, kWolfx };

struct EewArea {
  std::string name;   // prefecture/area name as received (Japanese)
  int scaleFrom = 0;  // internal scale: 10=1, 20=2, ..., 45=5-, 70=7
  int scaleTo = 0;
};

struct EewEvent {
  EewSource source = EewSource::kP2pQuake;
  int code = 0;               // internal: 561 forecast / 562 warning (P2PQuake 556 maps to 562)
  std::string eventId;        // P2PQuake _id/id; Wolfx EventID
  std::optional<int> serial;  // report number; nullopt if absent
  bool isCancel = false;
  bool isFinal = false;       // Wolfx isFinal: last report for event
  bool isAssumption = false;  // assumed hypocenter: params are placeholders
  std::string hypocenterName;              // Japanese, as received
  std::optional<double> magnitude;         // nullopt = unknown (Python "M:?")
  bool magnitudeOver10 = false;            // Python renders "M:>10.0"
  std::optional<double> depthKm;           // nullopt = unknown ("D:?")
  bool depthVeryShallow = false;           // depth == 0 ("D:Very shallow")
  bool depthOver500 = false;               // Python renders "D:>500km"
  std::optional<double> latitude;
  std::optional<double> longitude;
  std::string originTimeDisplay;  // "YYYY/MM/DD HH:MM" when known, else ""
  // Origin time as received, for the cross-path key only (never
  // rendered): P2PQuake earthquake.originTime / earthquake.time
  // when present, Wolfx OriginTime.  Python renders only
  // origin_time (the Wolfx converter's field), so the display
  // field above keeps Python semantics exactly.
  std::string originTimeKey;
  std::vector<EewArea> areas;     // capped, see kMaxAreas
  int maxScale = 0;               // max(scaleFrom, scaleTo) over areas
  bool areasTruncated = false;
};

inline constexpr std::size_t kEewMaxInputBytes = 64 * 1024;
inline constexpr std::size_t kEewMaxAreas = 64;

// Parse one P2PQuake WebSocket frame. Returns nullopt when the frame is not
// an EEW payload (code not 556; 561 Userquake / 562 evaluation are not EEW),
// is a test frame, is malformed JSON, or exceeds caps.
// The caller dispatches other codes (551 EQ, 552 tsunami, 554 preliminary)
// separately, as _dispatch_payload does (line 7543).
std::optional<EewEvent> parseP2pQuakeEew(const std::string& json);

// Wolfx frame classification: "heartbeat" frames are dropped,
// "jma_eew" is EEW.  There is no "jma_eq" type in the Wolfx
// API; earthquake redundancy polls jma_eqlist.json instead
// (parseWolfxEqList in net_parse.h).
enum class WolfxKind { kHeartbeat, kEew, kOther, kMalformed };
WolfxKind classifyWolfxFrame(const std::string& json);

// Parse one Wolfx jma_eew frame.  "Magnitude" is the current field;
// "Magunitude" is deprecated upstream and only a fallback.  WarnArea,
// isFinal and isAssumption are read (they were ignored).
std::optional<EewEvent> parseWolfxEew(const std::string& json);

// Internal scale -> label, Config.scale_to_label (line 272).
const char* scaleToLabel(int scale);

// Gating state machine mirroring handle_eew's send/drop decisions:
//  - invalid payload (no serial, maxScale 0, no areas, not cancel) dropped
//  - duplicate (eventId, serial) dropped; a cancel is sent only
//    when this unit broadcast that event, and only once (no empty
//    cancel, no Wolfx+P2PQuake double cancel)
//  - maxScale < minScale (EEW_MIN_SCALE default 30) dropped, but the
//    (eventId, serial) key is still recorded, exactly as in Python where
//    dedup registration precedes the filter check
//  - serial >= 4 reports are throttled to one send per 3.0 s per event;
//    a report inside the window is deferred (latest wins) and the caller
//    must re-present it via takeDeferred() once the delay elapses
// Dedup storage is bounded (Python _OrderedSet cap 5000; Lite default 256).
class EewGate {
 public:
  enum class Decision {
    kSend,           // send now
    kSendCancel,     // send cancellation now
    kDropInvalid,
    kDropDuplicate,
    kDropFiltered,   // below min scale (key already recorded)
    kDropNotFirst,   // first_cancel mode: non-first, non-cancel
    kDefer,          // throttled; see deferUntilEpochSec()
  };

  struct Config {
    int minScale = 30;             // Config.EEW_MIN_SCALE
    bool firstCancelOnly = false;  // Config.EEW_SEND_MODE == "first_cancel"
    double throttleSec = 3.0;      // THROTTLE_INTERVAL in handle_eew
    std::size_t dedupCap = 256;    // Python: 5000 (_MAX_EEW_IDS)
  };

  EewGate() = default;
  explicit EewGate(Config cfg) : cfg_(cfg) {}
  // Runtime config (EEW_MIN_SCALE / EEW_SEND_MODE): replaces the
  // thresholds without losing dedup/deferred state.
  void configure(int minScale, bool firstCancelOnly) {
    cfg_.minScale = minScale;
    cfg_.firstCancelOnly = firstCancelOnly;
  }
  Config config() const { return cfg_; }

  Decision evaluate(const EewEvent& ev, double nowEpochSec);
  double deferUntilEpochSec() const { return deferUntil_; }
  // Returns the deferred (latest) event when its delay has elapsed.
  std::optional<EewEvent> takeDeferred(double nowEpochSec);
  std::size_t dedupSize() const { return dedup_.size(); }

 private:
  bool rememberKey(const std::string& key);  // false if already present
  Config cfg_;
  std::deque<std::string> dedupOrder_;
  std::vector<std::string> dedup_;  // small; linear scan is intentional
  std::vector<std::string> seenEventIds_;
  std::vector<std::string> sentEventIds_;  // broadcast; cancel gate
  struct LastSent { std::string eventId; double at; };
  std::vector<LastSent> lastSent_;
  std::optional<EewEvent> deferred_;
  double deferUntil_ = 0;
};

}  // namespace jpeq_lite

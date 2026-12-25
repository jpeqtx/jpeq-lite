// Weather warning state table + diffing, mirroring the Python semantics in
// jpeq_tx_yakitama_40.py:
//   _apply_weather_state   (line 3521) state update / lifted detection
//   _send_all_unsent       (line 4069) warning-only snapshot send decision
//   _send_lifted_messages_if_ready (line 4301) lifted/downgrade send delay
//   _WARNING_TO_ADVISORY / _WARNING_TO_UPGRADE / _WARNING_TO_LOWER_WARNING
//                          (lines 2887-2924)
//   _get_warning_level_from_code (line 4054)
// Kinds are carried as 2-digit codes (int 0-99); Japanese names / English
// rendering live in the dictionary layer, not here. Areas are primary
// subdivision codes (MONITORED_AREAS, 142 areas in Python).
#pragma once

#include <cstdint>
#include <optional>
#include <vector>

namespace jpeq_lite {

// Level from kind code: 5 special, 4 urgent, 3 warning, 2 advisory, 1 other.
int warningLevelFromCode(int kindCode);
// Python _is_warning_kind(name): name contains 警報 but not 注意報, which for
// known codes is exactly level >= 3. Unknown codes resolve to a fallback
// name whose level matches _get_warning_level_from_code, so this holds.
bool isWarningKind(int kindCode);

struct KindState {
  int code = 0;
  int64_t issuedEpoch = 0;  // first-seen report time (reportDatetime or now)
  int64_t lastSeenEpoch = 0;
};

struct LiftedKind {
  int code = 0;                    // lifted warning kind code
  int64_t issuedEpoch = 0;         // when it had been issued
  bool downgrade = false;          // is_dg in Python
  std::optional<int> newCode;      // advisory/lower-warning code if downgrade
};

// One area's current kinds as observed from a source (R8 JSON or XML).
struct AreaObservation {
  uint32_t areaCode = 0;
  std::vector<int> kindCodes;             // active kinds (解除 already removed)
  std::optional<int64_t> reportEpoch;     // reportDatetime of the source entry
  bool liftedOk = true;  // false: do not judge lifted/downgrade for this area
                         // (Python lifted_ok_areas; partial-failure guard)
};

struct AreaSendChange {
  uint32_t areaCode = 0;
  std::vector<KindState> warningKinds;  // warning-only, fresh (not stale)
  std::vector<KindState> oldWarningKinds;
  bool upgrade = false;       // some kind's level rose vs old snapshot
  int maxLevel = 0;           // 3/4/5 as in _send_weather_messages
};

class WeatherStateTable {
 public:
  struct Config {
    std::size_t maxAreas = 160;       // Python MONITORED_AREAS: 142
    std::size_t maxKindsPerArea = 16;
    int64_t staleSec = 6 * 3600;      // Config.WARNING_STALE_HOURS = 6
    int64_t liftedDelaySec = 30;      // _LIFTED_SEND_DELAY_SEC
    int minLevel = 3;  // WEATHER_MIN_LEVEL: Lv.3 warning+ (2026-12-17)
  };
  WeatherStateTable() = default;
  explicit WeatherStateTable(Config cfg) : cfg_(cfg) {}
  // Runtime config (WARNING_STALE_HOURS).
  void setStaleSec(int64_t staleSec) { cfg_.staleSec = staleSec; }
  void setMinLevel(int minLevel) { cfg_.minLevel = minLevel; }
  int minLevel() const { return cfg_.minLevel; }

  // Apply one poll cycle. Areas absent from `observations` are NOT touched
  // (partial failure preserves state, Python 改修3a). Returns false if any
  // observation was rejected for exceeding bounds; rejected areas keep
  // their previous state unchanged, other areas still apply.
  bool apply(const std::vector<AreaObservation>& observations, int64_t nowEpoch);

  // Startup seeding: record current kinds and mark them already-sent so
  // recovery/startup does not re-send unchanged warnings. Mirrors
  // _periodic_loop startup snapshot sync (line 7607) combined with the
  // 120 s startup suppression in _send_all_unsent (TxSystem
  // _STARTUP_SUPPRESS_SEC = 120; note Config.STARTUP_SUPPRESS_SEC = 60 is
  // not the value the send path uses).
  // From 0.2.18 the sketch calls this only for areas whose sent
  // snapshot was restored from persistent state; a first boot
  // with no restored state applies the observation instead, so
  // warnings already in force are broadcast, not seeded away.
  void seedWithoutSend(const std::vector<AreaObservation>& observations,
                       int64_t nowEpoch);

  // Restore one area's persisted sent snapshot (warning kinds
  // already broadcast before a restart).  The kinds also become
  // the area's current kinds, stamped at savedEpoch, so the
  // first observation after restart diffs against them: an
  // unchanged warning stays silent, an added kind sends, and a
  // kind lifted while the unit was down produces a lifted
  // entry instead of vanishing.  Areas never restored have no
  // snapshot, so their first observation sends in full.
  void restoreSentSnapshot(uint32_t areaCode,
                           const std::vector<int>& kindCodes,
                           int64_t savedEpoch);

  // Warning-only snapshot changes ready to send (Python _send_all_unsent):
  // stale kinds (issued >= staleSec ago) are excluded; an unchanged
  // snapshot is not re-sent; an area whose warning kinds all disappear
  // clears its snapshot (so a later re-issue sends again) and produces no
  // change here (the lifted path reports it). Calling this consumes the
  // pending changes.
  std::vector<AreaSendChange> collectSendable(int64_t nowEpoch);

  // Lifted/downgrade entries ready to send. Python waits liftedDelaySec
  // after the last warning send; pass that timestamp. Consumes entries.
  // A kind that reappears before collection cancels its pending lifted
  // entry (Python _apply_weather_state, line 3561).
  std::vector<std::pair<uint32_t, std::vector<LiftedKind>>> collectLifted(
      int64_t nowEpoch, int64_t lastWarningSendEpoch);

  std::vector<KindState> kindsOf(uint32_t areaCode) const;
  // Sent snapshot per area (warning kinds already broadcast),
  // for persistence.  Saving current kinds instead would mark
  // a change still held for sending as already sent, and a
  // restart would then never broadcast it.
  std::vector<std::pair<uint32_t, std::vector<int>>> sentSnapshot()
      const {
    std::vector<std::pair<uint32_t, std::vector<int>>> out;
    for (const auto& a : areas_) {
      if (!a.hasSnapshot) continue;
      std::vector<int> codes;
      for (const auto& k : a.lastSentSnapshot) codes.push_back(k.code);
      if (!codes.empty()) out.push_back({a.code, codes});
    }
    return out;
  }
  // DM query enumeration: every tracked area with its current kinds.
  std::vector<std::pair<uint32_t, std::vector<KindState>>> allAreas()
      const {
    std::vector<std::pair<uint32_t, std::vector<KindState>>> out;
    for (const auto& a : areas_) out.push_back({a.code, a.kinds});
    return out;
  }
  std::size_t areaCount() const { return areas_.size(); }
  std::size_t pendingLiftedCount() const;

 private:
  struct Area {
    uint32_t code = 0;
    std::vector<KindState> kinds;        // all kinds incl. advisories
    bool unsent = false;
    int64_t updatedEpoch = 0;
    std::vector<KindState> lastSentSnapshot;  // warning-only
    bool hasSnapshot = false;
    std::vector<LiftedKind> pendingLifted;
  };
  Area* findOrCreate(uint32_t code);
  const Area* find(uint32_t code) const;
  Config cfg_;
  std::vector<Area> areas_;
};

}  // namespace jpeq_lite

#include "jpeq_lite/weather_state.h"

#include <algorithm>

namespace jpeq_lite {
namespace {

// _WARNING_TO_ADVISORY (line 2887): warning/special/urgent -> advisory code.
int advisoryCodeFor(int code) {
  switch (code) {
    case 3: case 43: case 33: return 10;
    case 5: case 35: return 15;
    case 2: case 32: return 13;
    case 6: case 36: return 12;
    case 7: case 37: return 16;
    case 8: case 48: case 38: return 19;
    case 9: case 49: case 39: return 29;
    case 4: return 18;
    default: return -1;
  }
}
// _WARNING_TO_UPGRADE (line 2900): lower -> codes that count as upgrade.
bool isUpgradeOf(int oldCode, int newCode) {
  switch (oldCode) {
    case 3: return newCode == 43 || newCode == 33;
    case 43: return newCode == 33;
    case 5: return newCode == 35;
    case 2: return newCode == 32;
    case 6: return newCode == 36;
    case 7: return newCode == 37;
    case 8: return newCode == 48 || newCode == 38;
    case 48: return newCode == 38;
    case 9: return newCode == 49 || newCode == 39;
    case 49: return newCode == 39;
    default: return false;
  }
}
// _WARNING_TO_LOWER_WARNING (line 2913): higher -> lower warning codes.
bool isLowerWarningOf(int oldCode, int newCode) {
  switch (oldCode) {
    case 33: return newCode == 43 || newCode == 3;
    case 43: return newCode == 3;
    case 35: return newCode == 5;
    case 32: return newCode == 2;
    case 36: return newCode == 6;
    case 37: return newCode == 7;
    case 38: return newCode == 48 || newCode == 8;
    case 48: return newCode == 8;
    case 39: return newCode == 49 || newCode == 9;
    case 49: return newCode == 9;
    default: return false;
  }
}
bool containsCode(const std::vector<int>& v, int code) {
  return std::find(v.begin(), v.end(), code) != v.end();
}
bool sameKindCodes(const std::vector<KindState>& a,
                   const std::vector<KindState>& b) {
  if (a.size() != b.size()) return false;
  for (const auto& k : a) {
    bool found = false;
    for (const auto& o : b)
      if (o.code == k.code) { found = true; break; }
    if (!found) return false;
  }
  return true;
}

}  // namespace

int warningLevelFromCode(int code) {
  switch (code) {
    case 32: case 33: case 35: case 36: case 37: case 38: case 39: return 5;
    case 43: case 48: case 49: return 4;
    case 2: case 3: case 4: case 5: case 6: case 7: case 8: case 9: return 3;
    case 10: case 12: case 13: case 14: case 15: case 16: case 17:
    case 18: case 19: case 20: case 21: case 22: case 23: case 24:
    case 25: case 26: case 29: return 2;
    default: return 1;
  }
}
bool isWarningKind(int code) { return warningLevelFromCode(code) >= 3; }

WeatherStateTable::Area* WeatherStateTable::findOrCreate(uint32_t code) {
  for (auto& a : areas_)
    if (a.code == code) return &a;
  if (areas_.size() >= cfg_.maxAreas) return nullptr;
  areas_.push_back(Area{});
  areas_.back().code = code;
  return &areas_.back();
}
const WeatherStateTable::Area* WeatherStateTable::find(uint32_t code) const {
  for (const auto& a : areas_)
    if (a.code == code) return &a;
  return nullptr;
}

bool WeatherStateTable::apply(const std::vector<AreaObservation>& obs,
                              int64_t now) {
  bool allOk = true;
  for (const auto& o : obs) {
    // Validate before mutating: a rejected observation changes nothing.
    std::vector<int> newCodes;
    for (int c : o.kindCodes)
      if (!containsCode(newCodes, c)) newCodes.push_back(c);
    if (newCodes.size() > cfg_.maxKindsPerArea) { allOk = false; continue; }
    Area* area = findOrCreate(o.areaCode);
    if (!area) { allOk = false; continue; }

    std::vector<KindState> prev = area->kinds;
    std::vector<KindState> next;
    for (int c : newCodes) {
      KindState ks;
      ks.code = c;
      ks.lastSeenEpoch = now;
      auto it = std::find_if(prev.begin(), prev.end(),
                             [&](const KindState& k) { return k.code == c; });
      if (it != prev.end()) {
        ks.issuedEpoch = it->issuedEpoch;  // continuing kind keeps issue time
      } else {
        // New kind: issue time is the report time when known (改修3b).
        ks.issuedEpoch = o.reportEpoch.value_or(now);
      }
      next.push_back(ks);
    }
    // Reappearing kind cancels its pending lifted entry.
    area->pendingLifted.erase(
        std::remove_if(area->pendingLifted.begin(), area->pendingLifted.end(),
                       [&](const LiftedKind& l) {
                         return containsCode(newCodes, l.code);
                       }),
        area->pendingLifted.end());

    if (o.liftedOk) {
      for (const auto& pk : prev) {
        if (containsCode(newCodes, pk.code)) continue;
        if (warningLevelFromCode(pk.code) < cfg_.minLevel) continue;
        bool upgraded = false;
        for (int nc : newCodes)
          if (isUpgradeOf(pk.code, nc)) { upgraded = true; break; }
        if (upgraded) continue;  // upgrade is reported via sendable change
        LiftedKind lifted;
        lifted.code = pk.code;
        lifted.issuedEpoch = pk.issuedEpoch;
        int adv = advisoryCodeFor(pk.code);
        if (adv >= 0 && containsCode(newCodes, adv)) {
          lifted.downgrade = true;
          lifted.newCode = adv;
        } else {
          for (int nc : newCodes) {
            if (isLowerWarningOf(pk.code, nc)) {
              lifted.downgrade = true;
              lifted.newCode = nc;
              break;
            }
          }
        }
        area->pendingLifted.push_back(lifted);
      }
    }
    bool changed = !sameKindCodes(prev, next);
    area->kinds = std::move(next);
    if (changed) {
      area->unsent = true;
      area->updatedEpoch = now;
    }
  }
  return allOk;
}

void WeatherStateTable::seedWithoutSend(
    const std::vector<AreaObservation>& obs, int64_t now) {
  apply(obs, now);
  // Only observed areas are primed.  Priming every tracked area
  // cleared the sent snapshot of areas missing from a partial
  // first cycle, so their in-force warnings were re-broadcast
  // when the area reappeared in a later cycle.
  for (auto& area : areas_) {
    bool observed = false;
    for (const auto& o : obs)
      if (o.areaCode == area.code) { observed = true; break; }
    if (!observed) continue;
    area.unsent = false;
    area.pendingLifted.clear();
    area.lastSentSnapshot.clear();
    for (const auto& k : area.kinds)
      if (warningLevelFromCode(k.code) >= cfg_.minLevel)
        area.lastSentSnapshot.push_back(k);
    area.hasSnapshot = !area.lastSentSnapshot.empty();
  }
}

void WeatherStateTable::restoreSentSnapshot(
    uint32_t areaCode, const std::vector<int>& kindCodes,
    int64_t savedEpoch) {
  Area* area = findOrCreate(areaCode);
  if (!area) return;
  area->kinds.clear();
  area->lastSentSnapshot.clear();
  for (int c : kindCodes) {
    bool dup = false;
    for (const auto& k : area->kinds)
      if (k.code == c) dup = true;
    if (dup) continue;
    KindState ks;
    ks.code = c;
    ks.issuedEpoch = savedEpoch;
    ks.lastSeenEpoch = savedEpoch;
    area->kinds.push_back(ks);
    if (warningLevelFromCode(c) >= cfg_.minLevel)
      area->lastSentSnapshot.push_back(ks);
  }
  area->hasSnapshot = !area->lastSentSnapshot.empty();
  area->unsent = false;
  area->pendingLifted.clear();
}

std::vector<AreaSendChange> WeatherStateTable::collectSendable(int64_t now) {
  struct Pending { std::size_t idx; int64_t updated; };
  std::vector<Pending> pending;
  for (std::size_t i = 0; i < areas_.size(); ++i)
    if (areas_[i].unsent) pending.push_back({i, areas_[i].updatedEpoch});
  // Python sends in updated_at order.
  std::sort(pending.begin(), pending.end(),
            [](const Pending& a, const Pending& b) {
              return a.updated < b.updated;
            });

  std::vector<AreaSendChange> out;
  for (const auto& p : pending) {
    Area& area = areas_[p.idx];
    area.unsent = false;
    std::vector<KindState> fresh;
    for (const auto& k : area.kinds) {
      if (warningLevelFromCode(k.code) < cfg_.minLevel) continue;
      if (now - k.issuedEpoch >= cfg_.staleSec) continue;  // stale: excluded
      fresh.push_back(k);
    }
    if (fresh.empty()) {
      area.lastSentSnapshot.clear();
      area.hasSnapshot = false;
      continue;
    }
    if (area.hasSnapshot && sameKindCodes(fresh, area.lastSentSnapshot))
      continue;  // unchanged snapshot: do not re-send
    AreaSendChange change;
    change.areaCode = area.code;
    change.warningKinds = fresh;
    change.oldWarningKinds = area.lastSentSnapshot;
    for (const auto& k : fresh) {
      int lv = warningLevelFromCode(k.code);
      change.maxLevel = std::max(change.maxLevel, lv);
      // Upgrade if same code was lower, or an upgrade-predecessor was present.
      for (const auto& old : area.lastSentSnapshot) {
        if (isUpgradeOf(old.code, k.code)) change.upgrade = true;
      }
    }
    area.lastSentSnapshot = fresh;
    area.hasSnapshot = true;
    out.push_back(std::move(change));
  }
  return out;
}

std::vector<std::pair<uint32_t, std::vector<LiftedKind>>>
WeatherStateTable::collectLifted(int64_t now, int64_t lastWarningSendEpoch) {
  std::vector<std::pair<uint32_t, std::vector<LiftedKind>>> out;
  if (now - lastWarningSendEpoch < cfg_.liftedDelaySec) return out;
  for (auto& area : areas_) {
    if (area.pendingLifted.empty()) continue;
    out.emplace_back(area.code, area.pendingLifted);
    area.pendingLifted.clear();
  }
  return out;
}

std::vector<KindState> WeatherStateTable::kindsOf(uint32_t areaCode) const {
  const Area* a = find(areaCode);
  return a ? a->kinds : std::vector<KindState>{};
}
std::size_t WeatherStateTable::pendingLiftedCount() const {
  std::size_t n = 0;
  for (const auto& a : areas_) n += a.pendingLifted.size();
  return n;
}

}  // namespace jpeq_lite

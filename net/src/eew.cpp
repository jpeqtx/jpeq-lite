#include "jpeq_lite/eew.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

#include "json_min.h"

namespace jpeq_lite {
namespace {

using detail::Json;

bool asBool(const Json* j, bool fallback) {
  if (!j) return fallback;
  if (j->type == Json::Type::kBool) return j->boolean;
  return fallback;
}
std::string asString(const Json* j) {
  if (!j) return "";
  if (j->isString()) return j->str;
  if (j->isNumber()) {
    // IDs may arrive as numbers; Python str()s them.
    long long v = static_cast<long long>(j->number);
    if (static_cast<double>(v) == j->number) return std::to_string(v);
    return std::to_string(j->number);
  }
  return "";
}
// Python float(x) semantics for magnitude/depth/coords: numbers and numeric
// strings parse; "", "-", null, non-numeric do not.
std::optional<double> asFloat(const Json* j) {
  if (!j) return std::nullopt;
  if (j->isNumber()) return j->number;
  if (j->isString()) {
    if (j->str.empty() || j->str == "-") return std::nullopt;
    char* endp = nullptr;
    double v = std::strtod(j->str.c_str(), &endp);
    if (endp == j->str.c_str() || *endp != '\0' || !std::isfinite(v))
      return std::nullopt;
    return v;
  }
  return std::nullopt;
}
std::optional<int> asInt(const Json* j) {
  auto f = asFloat(j);
  if (!f) return std::nullopt;
  return static_cast<int>(*f);
}

void fillMagnitudeDepthCoords(EewEvent& ev, const Json* hypo) {
  if (!hypo) return;
  ev.hypocenterName = asString(hypo->find("name"));
  auto mag = asFloat(hypo->find("magnitude"));
  if (mag && *mag > 10.0) {
    ev.magnitudeOver10 = true;
  } else if (mag && *mag >= 0) {
    ev.magnitude = mag;
  }  // negative / unparsable -> unknown, as in handle_eew ("M:?")
  auto depth = asFloat(hypo->find("depth"));
  if (depth && *depth > 500) {
    ev.depthOver500 = true;
  } else if (depth && *depth > 0) {
    ev.depthKm = depth;
  } else if (depth && *depth == 0) {
    ev.depthVeryShallow = true;
  }
  auto lat = asFloat(hypo->find("latitude"));
  auto lon = asFloat(hypo->find("longitude"));
  // Python INVALID_COORDS includes -200; range check subsumes it.
  if (lat && lon && *lat >= -90 && *lat <= 90 && *lon >= -180 && *lon <= 180) {
    ev.latitude = lat;
    ev.longitude = lon;
  }
}

void computeMaxScale(EewEvent& ev) {
  int m = 0;
  for (const auto& a : ev.areas) m = std::max({m, a.scaleFrom, a.scaleTo});
  ev.maxScale = m;
}

int wolfxIntensityScale(const std::string& s) {
  // Wolfx MaxIntensity wire form is "5弱"/"6強" (official Wolfx API
  // docs; "不明" when unknown).  The "5-"/"5+" short form (WarnArea
  // shindo) is accepted too.  Unknown -> 0, never a guessed 10;
  // the caller floors a warning (isWarn) at 5弱, the EEW warning
  // issuance threshold, so an unknown-intensity warning is not
  // filtered out.
  std::string t = s;
  const std::string prefix = "震度";
  if (t.rfind(prefix, 0) == 0) t = t.substr(prefix.size());
  if (t == "1") return 10;
  if (t == "2") return 20;
  if (t == "3") return 30;
  if (t == "4") return 40;
  if (t == "5-" || t == "5弱") return 45;
  if (t == "5+" || t == "5強") return 50;
  if (t == "6-" || t == "6弱") return 55;
  if (t == "6+" || t == "6強") return 60;
  if (t == "7") return 70;
  return 0;
}

std::string trim(const std::string& s) {
  std::size_t b = s.find_first_not_of(" \t\r\n");
  if (b == std::string::npos) return "";
  std::size_t e = s.find_last_not_of(" \t\r\n");
  return s.substr(b, e - b + 1);
}

}  // namespace

const char* scaleToLabel(int scale) {
  switch (scale) {
    case 0: return "0";
    case 10: return "1";
    case 20: return "2";
    case 30: return "3";
    case 40: return "4";
    case 45: return "5-";
    case 50: return "5+";
    case 55: return "6-";
    case 60: return "6+";
    case 70: return "7";
    default: return "?";
  }
}

std::optional<EewEvent> parseP2pQuakeEew(const std::string& json) {
  if (json.size() > kEewMaxInputBytes) return std::nullopt;
  Json root;
  if (!detail::parseJson(json, root) || root.type != Json::Type::kObject)
    return std::nullopt;
  auto code = asInt(root.find("code"));
  // P2PQuake EEW is code 556.  561 is Userquake and 562 is its
  // evaluation; accepting them (as Python's _dispatch_payload does)
  // silently drops every real P2PQuake EEW.  Wolfx frames keep the
  // internal 561/562 codes in parseWolfxEew below.
  if (!code || *code != 556) return std::nullopt;
  if (asBool(root.find("test"), false)) return std::nullopt;

  EewEvent ev;
  ev.source = EewSource::kP2pQuake;
  ev.code = 562;  // 556 is the EEW warning (警報) form
  const Json* issue = root.find("issue");
  if (issue && issue->type == Json::Type::kObject) {
    ev.eventId = asString(issue->find("eventId"));
    ev.serial = asInt(issue->find("serial"));
  }
  if (ev.eventId.empty()) ev.eventId = asString(root.find("_id"));
  if (ev.eventId.empty()) ev.eventId = asString(root.find("id"));
  if (!ev.serial) ev.serial = asInt(root.find("serial"));
  ev.isCancel = asBool(root.find("cancelled"), false) ||
                asBool(root.find("isCancel"), false) ||
                asBool(root.find("cancel"), false);

  const Json* eq = root.find("earthquake");
  if (eq && eq->type == Json::Type::kObject) {
    fillMagnitudeDepthCoords(ev, eq->find("hypocenter"));
    // handle_eew reads earthquake.origin_time (set by the Wolfx converter).
    // A native P2PQuake payload has no such key in the Python code path, so
    // this stays empty for P2PQuake unless the payload carries it.
    ev.originTimeDisplay = asString(eq->find("origin_time"));
    if (ev.originTimeDisplay.empty()) {
      // 556 earthquake.originTime "YYYY/MM/DD HH:MM:SS" -> display HH:MM,
      // same form the Wolfx converter produces.
      std::string origin = asString(eq->find("originTime"));
      auto sp = origin.find(' ');
      if (sp != std::string::npos) {
        std::string time = origin.substr(sp + 1);
        auto c2 = time.find(':', time.find(':') + 1);
        if (c2 != std::string::npos) time = time.substr(0, c2);
        ev.originTimeDisplay = origin.substr(0, sp) + " " + time;
      }
    }
    // Key-only origin time (cross_key.h): the EPSP EEW earthquake
    // object carries originTime; some payloads carry time.  Either
    // is taken as received and parsed by the key builder, which
    // rejects malformed values instead of guessing.
    ev.originTimeKey = asString(eq->find("originTime"));
    if (ev.originTimeKey.empty()) ev.originTimeKey = asString(eq->find("time"));
    if (ev.originTimeKey.empty()) ev.originTimeKey = ev.originTimeDisplay;
  }
  const Json* areas = root.find("areas");
  if (areas && areas->type == Json::Type::kArray) {
    for (const auto& a : areas->array) {
      if (a.type != Json::Type::kObject) continue;
      if (ev.areas.size() >= kEewMaxAreas) { ev.areasTruncated = true; break; }
      EewArea area;
      area.name = asString(a.find("name"));
      if (area.name.empty()) area.name = asString(a.find("pref"));
      area.scaleFrom = asInt(a.find("scaleFrom")).value_or(0);
      area.scaleTo = asInt(a.find("scaleTo")).value_or(0);
      ev.areas.push_back(std::move(area));
    }
  }
  computeMaxScale(ev);
  return ev;
}

WolfxKind classifyWolfxFrame(const std::string& json) {
  if (json.size() > kEewMaxInputBytes) return WolfxKind::kMalformed;
  Json root;
  if (!detail::parseJson(json, root) || root.type != Json::Type::kObject)
    return WolfxKind::kMalformed;
  std::string type = asString(root.find("type"));
  if (type == "heartbeat") return WolfxKind::kHeartbeat;
  if (type == "jma_eew") return WolfxKind::kEew;
  return WolfxKind::kOther;
}

std::optional<EewEvent> parseWolfxEew(const std::string& json) {
  if (json.size() > kEewMaxInputBytes) return std::nullopt;
  Json root;
  if (!detail::parseJson(json, root) || root.type != Json::Type::kObject)
    return std::nullopt;
  if (asString(root.find("type")) != "jma_eew") return std::nullopt;
  if (asBool(root.find("isTraining"), false)) return std::nullopt;

  EewEvent ev;
  ev.source = EewSource::kWolfx;
  bool isWarn = asBool(root.find("isWarn"), false);
  ev.code = isWarn ? 562 : 561;
  ev.isCancel = asBool(root.find("isCancel"), false);
  ev.eventId = asString(root.find("EventID"));
  ev.serial = asInt(root.find("Serial")).value_or(1);  // Python default 1
  ev.hypocenterName = asString(root.find("Hypocenter"));

  ev.isFinal = asBool(root.find("isFinal"), false);
  ev.isAssumption = asBool(root.find("isAssumption"), false);
  // "Magnitude" current, "Magunitude" deprecated fallback.  0 and
  // assumed-hypocenter placeholders are not measurements.
  auto mag = asFloat(root.find("Magnitude"));
  if (!mag) mag = asFloat(root.find("Magunitude"));
  if (mag && *mag != -1 && *mag != 0 && !ev.isAssumption) {
    if (*mag > 10.0) ev.magnitudeOver10 = true;
    else if (*mag > 0) ev.magnitude = mag;
  }
  auto depth = asFloat(root.find("Depth"));
  if (depth && *depth > 500) ev.depthOver500 = true;
  else if (depth && *depth > 0) ev.depthKm = depth;
  else if (depth && *depth == 0) ev.depthVeryShallow = true;
  auto lat = asFloat(root.find("Latitude"));
  auto lon = asFloat(root.find("Longitude"));
  if (lat && lon && *lat >= -90 && *lat <= 90 && *lon >= -180 && *lon <= 180) {
    ev.latitude = lat;
    ev.longitude = lon;
  }
  // OriginTime "YYYY/MM/DD HH:MM:SS" -> "YYYY/MM/DD HH:MM" (line 1739).
  std::string origin = asString(root.find("OriginTime"));
  ev.originTimeKey = origin;
  auto sp = origin.find(' ');
  if (sp != std::string::npos) {
    std::string date = origin.substr(0, sp);
    std::string time = origin.substr(sp + 1);
    auto c1 = time.find(':');
    auto c2 = (c1 == std::string::npos) ? std::string::npos
                                        : time.find(':', c1 + 1);
    if (c2 != std::string::npos) time = time.substr(0, c2);
    ev.originTimeDisplay = date + " " + time;
  }
  int scale = wolfxIntensityScale(trim(asString(root.find("MaxIntensity"))));
  if (scale == 0 && isWarn) scale = 45;  // warning implies >= 5弱
  // WarnArea: per-area forecast (Chiiki, Shindo1 upper, Shindo2
  // lower).  It was unread; only a hypocenter dummy area existed.
  const Json* warn = root.find("WarnArea");
  if (warn && warn->type == Json::Type::kArray) {
    for (const auto& wa : warn->array) {
      if (wa.type != Json::Type::kObject) continue;
      if (ev.areas.size() >= kEewMaxAreas) { ev.areasTruncated = true; break; }
      EewArea area;
      area.name = asString(wa.find("Chiiki"));
      area.scaleTo = wolfxIntensityScale(trim(asString(wa.find("Shindo1"))));
      area.scaleFrom = wolfxIntensityScale(trim(asString(wa.find("Shindo2"))));
      ev.areas.push_back(std::move(area));
    }
  }
  computeMaxScale(ev);
  if (ev.areas.empty() && !ev.hypocenterName.empty()) {
    EewArea area;
    area.name = ev.hypocenterName;
    area.scaleTo = scale;
    area.scaleFrom = 0;
    ev.areas.push_back(std::move(area));
    computeMaxScale(ev);
  } else if (scale > ev.maxScale) {
    // Headline MaxIntensity must not be lowered by partial WarnArea.
    EewArea area;
    area.name = ev.hypocenterName;
    area.scaleTo = scale;
    area.scaleFrom = 0;
    ev.areas.push_back(std::move(area));
    computeMaxScale(ev);
  }
  return ev;
}

bool EewGate::rememberKey(const std::string& key) {
  if (std::find(dedup_.begin(), dedup_.end(), key) != dedup_.end()) return false;
  dedup_.push_back(key);
  dedupOrder_.push_back(key);
  while (dedup_.size() > cfg_.dedupCap && !dedupOrder_.empty()) {
    std::string oldest = dedupOrder_.front();
    dedupOrder_.pop_front();
    auto it = std::find(dedup_.begin(), dedup_.end(), oldest);
    if (it != dedup_.end()) dedup_.erase(it);
  }
  return true;
}

EewGate::Decision EewGate::evaluate(const EewEvent& ev, double now) {
  if (!ev.serial && ev.maxScale == 0 && ev.areas.empty() && !ev.isCancel)
    return Decision::kDropInvalid;

  if (!ev.isCancel) {
    std::string key = ev.eventId;
    if (ev.serial) {
      std::string s = std::to_string(*ev.serial);
      if (s.size() < 4) s = std::string(4 - s.size(), '0') + s;  // zfill(4)
      key += ":" + s;
    }
    if (!rememberKey(key)) return Decision::kDropDuplicate;
  }

  bool isFirst;
  if (ev.serial) {
    isFirst = (*ev.serial == 1);
  } else {
    isFirst = !ev.eventId.empty() &&
              std::find(seenEventIds_.begin(), seenEventIds_.end(),
                        ev.eventId) == seenEventIds_.end();
  }
  if (cfg_.firstCancelOnly && !isFirst && !ev.isCancel)
    return Decision::kDropNotFirst;

  if (ev.isCancel) {
    // A cancellation is broadcast only for an event this unit
    // actually broadcast, and only once: a cancel for a filtered /
    // never-seen event (empty quote) and a second cancel from the
    // other route (Wolfx + P2PQuake) are both dropped.
    bool was_sent =
        std::find(sentEventIds_.begin(), sentEventIds_.end(),
                  ev.eventId) != sentEventIds_.end();
    if (!was_sent) {
      if (deferred_ && deferred_->eventId == ev.eventId)
        deferred_.reset();
      return Decision::kDropDuplicate;
    }
    sentEventIds_.erase(std::remove(sentEventIds_.begin(),
                                    sentEventIds_.end(), ev.eventId),
                        sentEventIds_.end());
    // Python clears per-event state; a later re-issue of the same eventId
    // is treated as new. Dedup keys are kept (Python keeps processed ids).
    lastSent_.erase(std::remove_if(lastSent_.begin(), lastSent_.end(),
                                   [&](const LastSent& l) {
                                     return l.eventId == ev.eventId;
                                   }),
                    lastSent_.end());
    seenEventIds_.erase(std::remove(seenEventIds_.begin(), seenEventIds_.end(),
                                    ev.eventId),
                        seenEventIds_.end());
    if (deferred_ && deferred_->eventId == ev.eventId) deferred_.reset();
    return Decision::kSendCancel;
  }

  if (ev.maxScale < cfg_.minScale) return Decision::kDropFiltered;

  if (!ev.eventId.empty() &&
      std::find(seenEventIds_.begin(), seenEventIds_.end(), ev.eventId) ==
          seenEventIds_.end()) {
    seenEventIds_.push_back(ev.eventId);
    if (seenEventIds_.size() > cfg_.dedupCap)
      seenEventIds_.erase(seenEventIds_.begin(),
                          seenEventIds_.begin() +
                              (seenEventIds_.size() - cfg_.dedupCap));
  }

  // Throttle serial >= 4 to one send per throttleSec (line 2002).
  // A final report is never deferred: no later serial supersedes it.
  if (ev.isFinal && deferred_ && deferred_->eventId == ev.eventId)
    deferred_.reset();
  if (ev.serial && *ev.serial >= 4 && !ev.isFinal) {
    double last = 0;
    for (const auto& l : lastSent_)
      if (l.eventId == ev.eventId) last = l.at;
    if (last > 0 && now - last < cfg_.throttleSec) {
      deferred_ = ev;  // latest wins; replaces any pending deferred report
      deferUntil_ = last + cfg_.throttleSec;
      return Decision::kDefer;
    }
  }
  bool found = false;
  for (auto& l : lastSent_)
    if (l.eventId == ev.eventId) { l.at = now; found = true; }
  if (!found) lastSent_.push_back({ev.eventId, now});
  if (!ev.eventId.empty() &&
      std::find(sentEventIds_.begin(), sentEventIds_.end(),
                ev.eventId) == sentEventIds_.end()) {
    sentEventIds_.push_back(ev.eventId);
    if (sentEventIds_.size() > cfg_.dedupCap)
      sentEventIds_.erase(sentEventIds_.begin(),
                          sentEventIds_.begin() +
                              (sentEventIds_.size() - cfg_.dedupCap));
  }
  return Decision::kSend;
}

std::optional<EewEvent> EewGate::takeDeferred(double now) {
  if (!deferred_ || now < deferUntil_) return std::nullopt;
  EewEvent ev = *deferred_;
  deferred_.reset();
  if (!ev.eventId.empty() &&
      std::find(sentEventIds_.begin(), sentEventIds_.end(),
                ev.eventId) == sentEventIds_.end())
    sentEventIds_.push_back(ev.eventId);
  bool found = false;
  for (auto& l : lastSent_)
    if (l.eventId == ev.eventId) { l.at = now; found = true; }
  if (!found) lastSent_.push_back({ev.eventId, now});
  return ev;
}

}  // namespace jpeq_lite

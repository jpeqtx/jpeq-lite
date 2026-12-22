// cross_key.cpp -- see cross_key.h and dedup-gap-resolution-v0.1.md.
#include "jpeq_lite/cross_key.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace jpeq_lite {
namespace {

struct NameCode {
  uint64_t hash;
  int code;
};
#include "cross_tables_inc.h"

std::optional<int> lookupName(const NameCode* table, std::size_t count,
                              const std::string& name_jp) {
  if (name_jp.empty()) return std::nullopt;
  uint64_t h = fnv1a64(name_jp);
  const NameCode* lo = table;
  const NameCode* hi = table + count;
  const NameCode* it = std::lower_bound(
      lo, hi, h, [](const NameCode& e, uint64_t v) { return e.hash < v; });
  if (it != hi && it->hash == h) return it->code;
  return std::nullopt;
}

// Civil date <-> days (Howard Hinnant's algorithms, as in
// spec_from_dcr.hpp / net_render.cpp).
int64_t daysFromCivil(int64_t y, unsigned m, unsigned d) {
  y -= m <= 2;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + static_cast<int64_t>(doe) - 719468;
}
void civilFromDays(int64_t z, int64_t& y, unsigned& m, unsigned& d) {
  z += 719468;
  const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
  const unsigned doe = static_cast<unsigned>(z - era * 146097);
  const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  y = static_cast<int64_t>(yoe) + era * 400;
  const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const unsigned mp = (5 * doy + 2) / 153;
  d = doy - (153 * mp + 2) / 5 + 1;
  m = mp + (mp < 10 ? 3 : -9);
  y += m <= 2;
}

bool parseIntRange(const std::string& s, std::size_t pos, std::size_t len,
                   int& out) {
  if (pos + len > s.size()) return false;
  int v = 0;
  for (std::size_t i = 0; i < len; ++i) {
    char c = s[pos + i];
    if (c < '0' || c > '9') return false;
    v = v * 10 + (c - '0');
  }
  out = v;
  return true;
}

bool validCivil(int y, int mo, int d, int h, int mi, int sec) {
  if (y < 1970 || y > 2100 || mo < 1 || mo > 12 || d < 1 || d > 31 ||
      h < 0 || h > 23 || mi < 0 || mi > 59 || sec < 0 || sec > 60)
    return false;
  // Reject impossible dates (Feb 30) by round-tripping.
  int64_t days = daysFromCivil(y, static_cast<unsigned>(mo),
                               static_cast<unsigned>(d));
  int64_t ry;
  unsigned rm, rd;
  civilFromDays(days, ry, rm, rd);
  return ry == y && static_cast<int>(rm) == mo && static_cast<int>(rd) == d;
}

int64_t epochFromCivilUtc(int y, int mo, int d, int h, int mi, int sec) {
  return daysFromCivil(y, static_cast<unsigned>(mo),
                       static_cast<unsigned>(d)) *
             86400 +
         h * 3600 + mi * 60 + sec;
}

// How long an emitted subject state suppresses an unchanged copy.
// EQ/EEW subjects carry the origin minute, so the window only
// bounds memory; volcano/river levels persist for weeks and the
// satellite repeat cycle must stay suppressed across the exact
// dedup window (24 h), hence 30 days.
int64_t windowSecFor(const std::string& subject) {
  if (subject.rfind("volcano|", 0) == 0 || subject.rfind("river|", 0) == 0)
    return 30 * 86400;
  if (subject.rfind("typhoon|", 0) == 0) return 14 * 86400;
  if (subject.rfind("tsunami", 0) == 0) return 3 * 86400;
  return 2 * 86400;  // eq| / eew|
}

}  // namespace

uint64_t fnv1a64(const std::string& text) {
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : text) {
    h ^= c;
    h *= 1099511628211ULL;
  }
  return h;
}

std::string hashHex(const std::string& text) {
  char buf[17];
  std::snprintf(buf, sizeof(buf), "%016llx",
                static_cast<unsigned long long>(fnv1a64(text)));
  return buf;
}

std::optional<int> epicenterCodeForName(const std::string& name_jp) {
  return lookupName(kEpicenterNameCode,
                    sizeof(kEpicenterNameCode) / sizeof(NameCode), name_jp);
}
std::optional<int> tsunamiRegionCodeForName(const std::string& name_jp) {
  return lookupName(kTsunamiRegionNameCode,
                    sizeof(kTsunamiRegionNameCode) / sizeof(NameCode),
                    name_jp);
}
std::optional<int> volcanoCodeForName(const std::string& name_jp) {
  return lookupName(kVolcanoNameCode,
                    sizeof(kVolcanoNameCode) / sizeof(NameCode), name_jp);
}
std::optional<int> prefectureCodeForName(const std::string& name_jp) {
  return lookupName(kPrefectureNameCode,
                    sizeof(kPrefectureNameCode) / sizeof(NameCode), name_jp);
}

std::string utcMinuteKey(int month, int day, int hour, int minute) {
  char buf[24];
  std::snprintf(buf, sizeof(buf), "%02d/%02d %02d:%02d", month, day, hour,
                minute);
  return buf;
}

std::string utcMinuteKeyFromEpoch(int64_t epoch_sec) {
  int64_t days = epoch_sec / 86400;
  int64_t rem = epoch_sec % 86400;
  if (rem < 0) {
    rem += 86400;
    --days;
  }
  int64_t y;
  unsigned mo, d;
  civilFromDays(days, y, mo, d);
  return utcMinuteKey(static_cast<int>(mo), static_cast<int>(d),
                      static_cast<int>(rem / 3600),
                      static_cast<int>((rem % 3600) / 60));
}

std::optional<int64_t> parseJstDisplayToEpoch(const std::string& text) {
  // "YYYY/MM/DD HH:MM" or "YYYY/MM/DD HH:MM:SS" (JST).
  int y, mo, d, h, mi, sec = 0;
  if (text.size() != 16 && text.size() != 19) return std::nullopt;
  if (text[4] != '/' || text[7] != '/' || text[10] != ' ' ||
      text[13] != ':')
    return std::nullopt;
  if (!parseIntRange(text, 0, 4, y) || !parseIntRange(text, 5, 2, mo) ||
      !parseIntRange(text, 8, 2, d) || !parseIntRange(text, 11, 2, h) ||
      !parseIntRange(text, 14, 2, mi))
    return std::nullopt;
  if (text.size() == 19) {
    if (text[16] != ':' || !parseIntRange(text, 17, 2, sec))
      return std::nullopt;
  }
  if (!validCivil(y, mo, d, h, mi, sec)) return std::nullopt;
  return epochFromCivilUtc(y, mo, d, h, mi, sec) - 9 * 3600;
}

std::optional<int64_t> parseIso8601ToEpoch(const std::string& text) {
  // "YYYY-MM-DDTHH:MM:SS+09:00" / "...Z" / fractional seconds allowed.
  int y, mo, d, h, mi, sec;
  if (text.size() < 20) return std::nullopt;
  if (text[4] != '-' || text[7] != '-' || text[10] != 'T' ||
      text[13] != ':' || text[16] != ':')
    return std::nullopt;
  if (!parseIntRange(text, 0, 4, y) || !parseIntRange(text, 5, 2, mo) ||
      !parseIntRange(text, 8, 2, d) || !parseIntRange(text, 11, 2, h) ||
      !parseIntRange(text, 14, 2, mi) || !parseIntRange(text, 17, 2, sec))
    return std::nullopt;
  if (!validCivil(y, mo, d, h, mi, sec)) return std::nullopt;
  std::size_t pos = 19;
  if (pos < text.size() && text[pos] == '.') {
    ++pos;
    if (pos >= text.size() || text[pos] < '0' || text[pos] > '9')
      return std::nullopt;
    while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9')
      ++pos;
  }
  int64_t epoch = epochFromCivilUtc(y, mo, d, h, mi, sec);
  if (pos < text.size() && text[pos] == 'Z') {
    if (pos + 1 != text.size()) return std::nullopt;
    return epoch;
  }
  if (pos + 6 != text.size() || (text[pos] != '+' && text[pos] != '-') ||
      text[pos + 3] != ':')
    return std::nullopt;
  int oh, om;
  if (!parseIntRange(text, pos + 1, 2, oh) ||
      !parseIntRange(text, pos + 4, 2, om) || oh > 14 || om > 59)
    return std::nullopt;
  int64_t offset = oh * 3600 + om * 60;
  return text[pos] == '+' ? epoch - offset : epoch + offset;
}

std::optional<int64_t> parseTimeToEpoch(const std::string& text) {
  if (auto v = parseIso8601ToEpoch(text)) return v;
  return parseJstDisplayToEpoch(text);
}

std::string magnitudeFacetValue(std::optional<double> magnitude,
                                bool over10) {
  if (over10) return "ma>100";
  if (!magnitude || *magnitude < 0) return "ma?";
  if (*magnitude > 10.0) return "ma>100";
  long tenths = std::lround(*magnitude * 10.0);
  return "ma" + std::to_string(tenths);
}

std::string magnitudeFacetValueFromCode(int ma_code) {
  // ma is magnitude in tenths; 101+ are the special classes
  // (unknown / assumptive / over-range) in the dcr dictionary.
  if (ma_code >= 0 && ma_code <= 100)
    return "ma" + std::to_string(ma_code);
  if (ma_code == 126) return "ma>100";  // hypocenter special: over range
  return "ma?";
}

std::string intensityFacetValueFromScale(int scale) {
  switch (scale) {
    case 0: return "i0";
    case 10: return "i1";
    case 20: return "i2";
    case 30: return "i3";
    case 40: return "i4";
    case 45: return "i5-";
    case 50: return "i5+";
    case 55: return "i6-";
    case 60: return "i6+";
    case 70: return "i7";
    default: return "i?";
  }
}

std::string intensityFacetValueFromUpperCode(int ul_code) {
  // seismic_intensity_upper: 1=0, 2=1, ..., 6=5-, 7=5+, 8=6-, 9=6+,
  // 10=7, 11="or greater" suffix class, 14=none, 15=unknown.
  switch (ul_code) {
    case 1: case 14: return "i0";
    case 2: return "i1";
    case 3: return "i2";
    case 4: return "i3";
    case 5: return "i4";
    case 6: return "i5-";
    case 7: return "i5+";
    case 8: return "i6-";
    case 9: return "i6+";
    case 10: return "i7";
    default: return "i?";
  }
}

std::string intensityFacetValueFromEsCode(int es_code) {
  // seismic_intensity (Dc3): 1=<4, 2=4, 3=5-, 4=5+, 5=6-, 6=6+, 7=7.
  // "<4" cannot be matched to a network max scale exactly; it is
  // its own value so a Dc3 <4 report never suppresses a network
  // report with a known scale (and vice versa).
  switch (es_code) {
    case 1: return "i<4";
    case 2: return "i4";
    case 3: return "i5-";
    case 4: return "i5+";
    case 5: return "i6-";
    case 6: return "i6+";
    case 7: return "i7";
    default: return "i?";
  }
}

namespace {
std::string epiSubject(const char* kind, const std::string& minute,
                       std::optional<int> code,
                       const std::string& name_jp) {
  std::string s = kind;
  s += "|";
  s += minute;
  if (code) {
    s += "|ep" + std::to_string(*code);
  } else if (!name_jp.empty()) {
    s += "|name" + hashHex(name_jp);
  } else {
    s += "|name?";
  }
  return s;
}
}  // namespace

std::string eqIntensityFacetValue(int scale) {
  if (scale <= 0) return "i?";
  if (scale < 40) return "i<4";
  return intensityFacetValueFromScale(scale);
}

std::string eqSubject(const std::string& origin_utc_minute,
                      std::optional<int> epicenter_code,
                      const std::string& hypocenter_name_jp) {
  return epiSubject("eq", origin_utc_minute, epicenter_code,
                    hypocenter_name_jp);
}
std::string eewSubject(const std::string& origin_utc_minute,
                       std::optional<int> epicenter_code,
                       const std::string& hypocenter_name_jp) {
  return epiSubject("eew", origin_utc_minute, epicenter_code,
                    hypocenter_name_jp);
}
std::string volcanoSubject(std::optional<int> volcano_code,
                           const std::string& volcano_name_jp) {
  if (volcano_code) return "volcano|vo" + std::to_string(*volcano_code);
  return "volcano|name" + hashHex(volcano_name_jp);
}
std::string riverSubject(std::optional<int64_t> river_code,
                         const std::string& river_name_jp,
                         const std::string& pref_jp) {
  if (river_code) return "river|" + std::to_string(*river_code);
  return "river|name" + hashHex(river_name_jp + "|" + pref_jp);
}
std::string typhoonSubject(int number) {
  return "typhoon|no" + std::to_string(number);
}

std::optional<int> volcanoLevelFromDw(int dw) {
  if (dw >= 11 && dw <= 15) return dw - 10;   // level 1-5
  if (dw >= 21 && dw <= 25) return dw - 20;   // phenomenon classes 1-5
  if (dw == 35) return 1;                     // submarine: be mindful
  if (dw == 36) return 2;                     // offshore vigilance
  return std::nullopt;                        // 52/62 eruption, 127 other
}

std::optional<int> riverLevelFromLv(int lv) {
  if (lv == 1) return 1;                  // lifted
  if (lv >= 2 && lv <= 4) return lv + 1;  // vigilance/danger/occurrence
  return std::nullopt;
}

std::optional<int> tsunamiRankFromDw(int dw) {
  switch (dw) {
    case 1: return 0;  // no tsunami
    case 2: return 0;  // cancellation of warning
    case 3: return 2;  // tsunami warning
    case 4: return 3;  // major tsunami warning
    case 5: return 3;  // major tsunami warning: issued
    default: return std::nullopt;  // 15 other / unknown
  }
}

namespace {
// Origin/event month: the frame carries the announcement month and
// only the day for origin/event/base times.  When that day is after
// the announcement day, the instant belongs to the previous month.
std::string minuteWithMonth(const SatFields& f, int day, int hour,
                            int minute) {
  int month = f.at_month;
  if (day > f.at_day) month = month == 1 ? 12 : month - 1;
  return utcMinuteKey(month, day, hour, minute);
}
}  // namespace

std::string weatherFamilyFromNetCode(int code) {
  switch (code) {
    case 2: case 32: return "snowstorm";
    case 3: case 33: case 43: case 10: return "rain";
    case 5: case 35: case 15: return "storm";
    case 6: case 36: case 12: return "snow";
    case 7: case 37: case 16: return "wave";
    case 8: case 38: case 48: case 19: return "surge";
    case 9: case 39: case 49: case 29: return "landslide";
    default: return "";
  }
}
std::string weatherFamilyFromSatWw(int ww) {
  switch (ww) {
    case 1: return "snowstorm";
    case 2: case 21: return "rain";
    case 3: return "storm";
    case 4: return "snow";
    case 5: return "wave";
    case 6: return "surge";
    case 7: return "all";
    case 22: return "tornado";
    case 23: return "landslide";
    default: return "";
  }
}
int weatherLevelFromSatWw(int ww) {
  if (ww >= 1 && ww <= 7) return 5;
  if (ww == 21 || ww == 23) return 4;
  if (ww == 22) return 3;
  return 0;
}
std::string weatherSubject(int64_t office, const std::string& family) {
  return "wx|" + std::to_string(office) + "|" + family;
}

CrossIdentity satelliteIdentity(const SatFields& f) {
  CrossIdentity id;
  switch (f.dc) {
    case 1: {  // EEW
      std::string subj = eewSubject(
          minuteWithMonth(f, f.ot_day, f.ot_hour, f.ot_minute), f.ep, "");
      if (f.it == 2) {
        id.clear_subjects = true;
        id.add(subj, "state", "cancelled");
      } else {
        id.add(subj, "hypo", magnitudeFacetValueFromCode(f.ma));
        id.add(subj, "int", intensityFacetValueFromUpperCode(f.ul));
      }
      break;
    }
    case 2: {  // hypocenter
      std::string subj = eqSubject(
          minuteWithMonth(f, f.ot_day, f.ot_hour, f.ot_minute), f.ep, "");
      if (f.it == 2) {
        id.clear_subjects = true;
        id.add(subj, "state", "cancelled");
      } else {
        id.add(subj, "hypo", magnitudeFacetValueFromCode(f.ma));
      }
      break;
    }
    case 3: {  // intensity by prefecture; facet is the max scale
      // Dc3 carries no epicenter code, so its subject cannot use
      // ep.  The network EQ identity therefore also carries an
      // "eqint|<minute>" subject with the max-intensity facet, and
      // Dc3 collides there.  Distinct quakes in the same minute
      // with the same max intensity: the Dc3 copy is suppressed
      // only when the network report of (one of) them already
      // emitted that intensity facet -- the hypocenter facet of
      // the other quake still flows via Dc2 / network hypo.
      std::string subj = "eqint|" +
                         minuteWithMonth(f, f.ot_day, f.ot_hour, f.ot_minute);
      int best = 0;
      for (const auto& s : f.sites) best = std::max(best, s.a);
      if (f.it == 2) {
        id.clear_subjects = true;
        id.add(subj, "state", "cancelled");
      } else if (best > 0) {
        id.add(subj, "int", intensityFacetValueFromEsCode(best));
      }
      break;
    }
    case 5: {  // tsunami, per-region grade facets
      auto rank = tsunamiRankFromDw(f.dw);
      if (f.it == 2) {
        id.clear_subjects = true;
        id.add("tsunami", "state", "lifted");
        break;
      }
      for (const auto& s : f.sites) {
        std::string value =
            rank ? "g" + std::to_string(*rank)
                 : "g?dw" + std::to_string(f.dw);
        id.add("tsunami", "r" + std::to_string(s.pl), value);
      }
      if (f.sites.empty() && f.dw == 2) {
        // Cancellation with no site list: full lift.
        id.clear_subjects = true;
        id.add("tsunami", "state", "lifted");
      }
      break;
    }
    case 8: {  // volcano
      std::string subj = volcanoSubject(f.vo, "");
      if (f.it == 2) {
        id.add(subj, "level", "1");
        break;
      }
      if (auto level = volcanoLevelFromDw(f.dw)) {
        id.add(subj, "level", std::to_string(*level));
      } else if (f.dw == 52 || f.dw == 62) {
        // Eruption event: distinct from a warning-level change.
        // The network VFVO50 path carries no eruption facet, so an
        // eruption and a level raise both emit; repeats of the
        // same eruption minute suppress.
        // One "event" facet for eruption/unknown codes so a
        // change away and back (dw52 -> dw53 -> dw52) emits each
        // time instead of matching the retained first value.
        id.add(subj, "event",
               "eruption|" +
                   minuteWithMonth(f, f.td_day, f.td_hour, f.td_minute) +
                   (f.dw == 62 ? "|apparent" : ""));
      } else {
        id.add(subj, "event", "dw" + std::to_string(f.dw));
      }
      break;
    }
    case 11: {  // river flood, one subject per site
      for (const auto& s : f.sites) {
        std::string subj = riverSubject(s.pl, "", "");
        if (f.it == 2 || s.a == 1) {
          id.add(subj, "level", "1");  // lifted
        } else if (auto level = riverLevelFromLv(s.a)) {
          id.add(subj, "level", std::to_string(*level));
        } else {
          id.add(subj, "level", "lv" + std::to_string(s.a));
        }
      }
      break;
    }
    case 12: {  // typhoon
      if (f.tn <= 0) break;
      std::string subj = typhoonSubject(f.tn);
      std::string base =
          minuteWithMonth(f, f.bt_day, f.bt_hour, f.bt_minute);
      // Du distinguishes estimate/forecast steps sharing one Bt
      // (Table 4.1.2-47: valid time is Bt+Du); without it every
      // forecast step after the first was suppressed as the same
      // facet.  Analysis (dt1, du0) keeps the plain form so it
      // still matches the network analysis facet ("...|dt1").
      std::string facet = base + "|dt" + std::to_string(f.dt);
      if (f.dt != 1 || f.du != 0)
        facet += "|du" + std::to_string(f.du);
      id.add(subj, "analysis", facet);
      // No class facet: a satellite frame exists only while the
      // typhoon is a typhoon, and the network transition to
      // extratropical/TD is carried by its own class facet +
      // force_emit.  A class=typhoon facet here would make the
      // network copy after a satellite frame look new.
      break;
    }
    case 10: {  // weather: one subject per office + kind family
      // Ar (Table 4.1.2-39): 1 issued, 2 lifted.  A lifted facet
      // value "1" differs from any issued level, so the lift
      // emits; a later re-issue differs again and emits.  Level
      // changes (record rain Lv.4 -> special Lv.5, and back via
      // lift + re-issue) likewise change the facet.
      for (const auto& s : f.sites) {
        std::string family = weatherFamilyFromSatWw(s.a);
        if (family.empty()) continue;  // other/unknown: no join
        int level = weatherLevelFromSatWw(s.a);
        std::string value =
            (f.ar == 2 || f.it == 2) ? "1" : std::to_string(level);
        id.add(weatherSubject(s.pl, family), "level", value);
      }
      break;
    }
    default:
      break;  // Dc4/6/9/14: no network counterpart identity
  }
  return id;
}

// ---- arbiter ----------------------------------------------------------

CrossArbiter::Entry* CrossArbiter::find(const std::string& subject,
                                        int64_t now_sec) {
  for (auto& e : entries_) {
    if (e.subject != subject) continue;
    if (now_sec - e.last_sec > windowSecFor(subject)) {
      // Stale state: forget it, the report is new again.
      e.facets.clear();
      e.last_sec = now_sec;
    }
    return &e;
  }
  if (entries_.size() >= kMaxSubjects) {
    // Evict the least recently touched subject.
    auto oldest = std::min_element(
        entries_.begin(), entries_.end(),
        [](const Entry& a, const Entry& b) { return a.last_sec < b.last_sec; });
    entries_.erase(oldest);
  }
  entries_.push_back(Entry{subject, {}, now_sec, CrossSource::kSatellite});
  return &entries_.back();
}

namespace {
// Origin-minute alias (2026-12-19, real duplicates): the same
// event's origin minute differs by one minute between sources
// (P2P EEW 21:54 vs DCR EEW 21:55, same epicenter/M/I; P2P EQ
// 21:50 vs Wolfx EQ 21:49, same epicenter/M/I).  Exact-minute
// subjects therefore never collided and both copies sent.
// Subjects eq|MM/DD HH:MM|<ep/name>, eew|... and eqint|MM/DD
// HH:MM match an existing entry with the same kind+suffix and
// a minute within +-2 (truncation vs rounding, report vs
// origin).  Only an identical facet name+value counts as
// known: a changed magnitude/intensity still emits, and a
// cancellation (state facet) still emits.  Trade-off: a
// distinct quake at the same epicenter with identical M/I
// within 2 minutes is suppressed as the same report; its
// content would be identical to what was just sent.
bool parseMinuteSubject(const std::string& s, std::string& kind,
                        int64_t& minute_of_year, std::string& suffix) {
  size_t p1 = s.find('|');
  if (p1 == std::string::npos) return false;
  kind = s.substr(0, p1);
  if (kind != "eq" && kind != "eew" && kind != "eqint") return false;
  // "MM/DD HH:MM" is 11 chars after the first '|'.
  if (s.size() < p1 + 12) return false;
  int mo, d, h, mi;
  if (!parseIntRange(s, p1 + 1, 2, mo) || s[p1 + 3] != '/' ||
      !parseIntRange(s, p1 + 4, 2, d) || s[p1 + 6] != ' ' ||
      !parseIntRange(s, p1 + 7, 2, h) || s[p1 + 9] != ':' ||
      !parseIntRange(s, p1 + 10, 2, mi))
    return false;
  if (mo < 1 || mo > 12 || d < 1 || d > 31 || h > 23 || mi > 59)
    return false;
  minute_of_year =
      daysFromCivil(2024, static_cast<unsigned>(mo),
                    static_cast<unsigned>(d)) *
          1440 +
      h * 60 + mi;
  suffix = s.size() > p1 + 12 ? s.substr(p1 + 12) : "";
  return suffix.empty() || suffix[0] == '|';
}
bool minuteAliasSubject(const std::string& a, const std::string& b) {
  if (a == b) return true;
  std::string ka, kb, sa, sb;
  int64_t ma = 0, mb = 0;
  if (!parseMinuteSubject(a, ka, ma, sa) ||
      !parseMinuteSubject(b, kb, mb, sb))
    return false;
  if (ka != kb || sa != sb) return false;
  int64_t diff = ma > mb ? ma - mb : mb - ma;
  const int64_t kYearMinutes = 366LL * 1440;
  if (diff > kYearMinutes / 2) diff = kYearMinutes - diff;
  return diff <= 2;
}
}  // namespace

CrossDecision CrossArbiter::offer(CrossSource src, const CrossIdentity& id,
                                  bool is_update, int64_t now_sec) {
  (void)is_update;  // see header: changed values emit, equal suppress
  CrossDecision decision;
  decision.facet_new.assign(id.facets.size(), 0);
  if (id.facets.empty()) {
    decision.emit = true;
    return decision;
  }
  bool any_new = false;
  for (std::size_t i = 0; i < id.facets.size(); ++i) {
    const CrossFacet& facet = id.facets[i];
    Entry* entry = find(facet.subject, now_sec);
    bool known = false;
    for (const auto& kv : entry->facets) {
      if (kv.first == facet.name) {
        known = kv.second == facet.value;
        break;
      }
    }
    if (!known) {
      // Minute-alias entry (see parseMinuteSubject): identical
      // facet under a subject 1-2 minutes apart is the same
      // report from another source.
      for (const auto& e : entries_) {
        if (now_sec - e.last_sec > windowSecFor(e.subject)) continue;
        if (!minuteAliasSubject(e.subject, facet.subject)) continue;
        for (const auto& kv : e.facets)
          if (kv.first == facet.name && kv.second == facet.value)
            known = true;
        if (known) break;
      }
    }
    if (!known) {
      decision.facet_new[i] = 1;
      any_new = true;
    }
  }
  decision.emit = any_new || id.force_emit;
  if (!decision.emit) {
    // Keep subjects (and their minute aliases) alive while
    // repeats arrive.
    for (const auto& facet : id.facets) {
      if (Entry* e = find(facet.subject, now_sec)) e->last_sec = now_sec;
      for (auto& e : entries_)
        if (minuteAliasSubject(e.subject, facet.subject))
          e.last_sec = now_sec;
    }
    return decision;
  }
  // Merge (or replace, on full cancellation) the emitted state.
  // Subjects are collected first because find() may reallocate.
  std::vector<std::string> subjects;
  for (const auto& facet : id.facets) {
    if (std::find(subjects.begin(), subjects.end(), facet.subject) ==
        subjects.end())
      subjects.push_back(facet.subject);
  }
  if (id.clear_subjects) {
    for (const auto& subject : subjects) {
      if (Entry* e = find(subject, now_sec)) e->facets.clear();
    }
  }
  for (const auto& facet : id.facets) {
    Entry* entry = find(facet.subject, now_sec);
    entry->last_sec = now_sec;
    entry->src = src;
    bool replaced = false;
    for (auto& kv : entry->facets) {
      if (kv.first == facet.name) {
        kv.second = facet.value;
        replaced = true;
        break;
      }
    }
    if (!replaced &&
        entry->facets.size() < kMaxFacetsPerSubject)
      entry->facets.push_back({facet.name, facet.value});
  }
  return decision;
}


namespace {
std::string stateEsc(const std::string& s) {
  std::string o;
  for (char c : s) {
    if (c == '%') o += "%25";
    else if (c == '\t') o += "%09";
    else if (c == '\n') o += "%0A";
    else if (c == '\r') o += "%0D";
    else o += c;
  }
  return o;
}
std::string stateUnesc(const std::string& s) {
  std::string o;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '%' && i + 2 < s.size()) {
      std::string h = s.substr(i + 1, 2);
      if (h == "25") { o += '%'; i += 2; continue; }
      if (h == "09") { o += '\t'; i += 2; continue; }
      if (h == "0A") { o += '\n'; i += 2; continue; }
      if (h == "0D") { o += '\r'; i += 2; continue; }
    }
    o += s[i];
  }
  return o;
}
}  // namespace

void CrossArbiter::forgetIdentity(const CrossIdentity& id) {
  for (const auto& facet : id.facets) {
    entries_.erase(
        std::remove_if(entries_.begin(), entries_.end(),
                       [&](const Entry& e) {
                         return e.subject == facet.subject;
                       }),
        entries_.end());
  }
}

std::string CrossArbiter::serializeState() const {
  std::string o; char buf[40];
  for (const auto& e : entries_)
    for (const auto& f : e.facets) {
      o += "C\t" + stateEsc(e.subject) + "\t" + stateEsc(f.first) +
           "\t" + stateEsc(f.second);
      std::snprintf(buf, sizeof(buf), "\t%lld\t%d\n",
                    (long long)e.last_sec,
                    e.src == CrossSource::kNetwork ? 1 : 0);
      o += buf;
    }
  return o;
}
int CrossArbiter::restoreStateLine(
    const std::vector<std::string>& f) {
  if (f.size() != 6 || f[0] != "C") return 0;
  std::string subject = stateUnesc(f[1]);
  Entry* e = nullptr;
  for (auto& x : entries_) if (x.subject == subject) e = &x;
  if (!e) {
    if (entries_.size() >= kMaxSubjects) return 0;
    entries_.push_back(Entry{});
    e = &entries_.back(); e->subject = subject;
  }
  std::string name = stateUnesc(f[2]), value = stateUnesc(f[3]);
  bool found = false;
  for (auto& x : e->facets)
    if (x.first == name) { x.second = value; found = true; }
  if (!found && e->facets.size() < kMaxFacetsPerSubject)
    e->facets.emplace_back(name, value);
  e->last_sec = std::atoll(f[4].c_str());
  e->src = f[5] == "1" ? CrossSource::kNetwork
                       : CrossSource::kSatellite;
  return 1;
}
}  // namespace jpeq_lite

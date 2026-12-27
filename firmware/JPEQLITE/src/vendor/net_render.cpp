// net_render.cpp -- see net_render.h.  Python line numbers refer to
// jpeq_tx_yakitama_40.py (v4.0 candidate, the rendering authority).
#include "jpeq_lite/net_render.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace jpeq_lite {
namespace {

constexpr const char* kMarker = "(untranslated)";  // line 736

bool containsJapanese(const std::string& s) {
  // Same ranges as _JAPANESE_RE (line 735), UTF-8 decoded.
  size_t i = 0;
  while (i < s.size()) {
    uint8_t c = static_cast<uint8_t>(s[i]);
    uint32_t cp = 0;
    size_t n = 0;
    if (c < 0x80) { cp = c; n = 1; }
    else if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; n = 2; }
    else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; n = 3; }
    else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; n = 4; }
    else return true;  // invalid UTF-8: treat as leak, marker it
    if (i + n > s.size()) return true;
    for (size_t k = 1; k < n; ++k) {
      uint8_t cc = static_cast<uint8_t>(s[i + k]);
      if ((cc & 0xC0) != 0x80) return true;
      cp = (cp << 6) | (cc & 0x3F);
    }
    if ((cp >= 0x3040 && cp <= 0x30FF) || (cp >= 0x3400 && cp <= 0x4DBF) ||
        (cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0xF900 && cp <= 0xFAFF) ||
        (cp >= 0xFF00 && cp <= 0xFFEF))
      return true;
    i += n;
  }
  return false;
}

std::string fmt(const char* f, double v) {
  // "%.1f" by integer arithmetic (0.2.21): float printf pulls
  // _dtoa_r, which mallocs, and that malloc is where a
  // corrupted heap first aborts on the device.  Every call
  // site in this file passes "%.1f"; anything else keeps the
  // snprintf form.
  if (std::strcmp(f, "%.1f") == 0) {
    long long t = llround(v * 10.0);
    long long a = t < 0 ? -t : t;
    return std::string(t < 0 ? "-" : "") +
           std::to_string(a / 10) + "." + std::to_string(a % 10);
  }
  char buf[64];
  std::snprintf(buf, sizeof(buf), f, v);
  return buf;
}

// Magnitude part (EEW line 1947, EQ line 2257): M:>10.0 / M:<int> /
// M:<1 decimal> / M:? for unknown or negative.
std::string magnitudePart(const std::optional<double>& mag, bool over10) {
  if (over10) return "M:>10.0";
  if (!mag) return "M:?";
  double f = *mag;
  if (f > 10.0) return "M:>10.0";
  if (f < 0) return "M:?";
  if (f == std::floor(f)) return "M:" + std::to_string(static_cast<long long>(f));
  return "M:" + fmt("%.1f", f);
}

// Depth part (EEW line 1959, EQ line 2269).
std::string depthPart(const std::optional<double>& depth, bool very_shallow,
                      bool over500) {
  if (over500) return "D:>500km";
  if (very_shallow) return "D:Very shallow";
  if (!depth) return "D:?";
  double f = *depth;
  if (f > 500) return "D:>500km";
  if (f > 0) return "D:" + std::to_string(static_cast<long long>(f)) + "km";
  if (f == 0) return "D:Very shallow";
  return "D:?";
}

bool validCoords(const std::optional<double>& lat,
                 const std::optional<double>& lon) {
  return lat && lon && *lat >= -90 && *lat <= 90 && *lon >= -180 &&
         *lon <= 180;
}

std::string coordPart(double lat, double lon) {
  // "(35.6N, 140.1E)" (line 1970)
  return "(" + fmt("%.1f", std::fabs(lat)) + (lat >= 0 ? "N, " : "S, ") +
         fmt("%.1f", std::fabs(lon)) + (lon >= 0 ? "E)" : "W)");
}

std::string join(const std::vector<std::string>& parts, const char* sep) {
  std::string out;
  for (size_t i = 0; i < parts.size(); ++i) {
    if (i) out += sep;
    out += parts[i];
  }
  return out;
}

void finish(NetMessage& msg, const RenderOptions& opt) {
  msg.is_test = opt.is_test;
  if (opt.is_test)
    for (auto& line : msg.lines) line.text = "[[TEST]] " + line.text;
}

void addLine(NetMessage& msg, std::string text, int priority) {
  msg.lines.push_back({std::move(text), priority});
}



// _parse_time (line 2059): "HH:MM:SS" -> "HH:MM" (first two fields).
std::string parseTimeTruncate(const std::string& t) {
  size_t first = t.find(':');
  if (first == std::string::npos) return t;
  size_t second = t.find(':', first + 1);
  if (second == std::string::npos) return t;
  return t.substr(0, second);
}

}  // namespace

std::string formatJst(int64_t epoch_sec, bool with_date) {
  // JST = UTC+9, no DST.  Civil-from-days (Howard Hinnant's algorithm).
  int64_t t = epoch_sec + 9 * 3600;
  int64_t days = t / 86400;
  int64_t secs = t % 86400;
  if (secs < 0) { secs += 86400; --days; }
  int hh = static_cast<int>(secs / 3600);
  int mm = static_cast<int>((secs % 3600) / 60);
  char buf[32];
  if (!with_date) {
    std::snprintf(buf, sizeof(buf), "%02d:%02d", hh, mm);
    return buf;
  }
  int64_t z = days + 719468;
  int64_t era = (z >= 0 ? z : z - 146096) / 146097;
  unsigned doe = static_cast<unsigned>(z - era * 146097);
  unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  int64_t y = static_cast<int64_t>(yoe) + era * 400;
  unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  unsigned mp = (5 * doy + 2) / 153;
  unsigned d = doy - (153 * mp + 2) / 5 + 1;
  unsigned m = mp < 10 ? mp + 3 : mp - 9;
  if (m <= 2) ++y;
  std::snprintf(buf, sizeof(buf), "%04lld/%02u/%02u %02d:%02d",
                static_cast<long long>(y), m, d, hh, mm);
  return buf;
}

// ---- fixed tables -------------------------------------------------------

const char* warningKindEn(int code) {
  // WARNING_CODE_TO_NAME (line 440) joined with _WARNING_TYPE_EN
  // (line 492).  Codes absent here are unknown: caller renders
  // "UNK WARNING (code:xx)" (line 4170).
  switch (code) {
    case 2: case 32: return "Snowstorm";
    case 3: case 33: case 10: return "Heavy Rain";
    case 43: return "Heavy Rain (Urgent)";
    case 4: case 18: return "Flood";
    case 5: case 35: return "Storm";
    case 6: case 36: case 12: return "Heavy Snow";
    case 7: case 37: case 16: return "High Wave";
    case 8: case 38: case 19: return "Storm Surge";
    case 48: return "Storm Surge (Urgent)";
    case 9: case 39: case 29: return "Landslide";
    case 49: return "Landslide (Urgent)";
    case 13: return "Snow and Wind";
    case 14: return "Thunderstorm";
    case 15: return "Strong Wind";
    case 17: return "Snowmelt";
    case 20: return "Dense Fog";
    case 21: return "Dry Air";
    case 22: return "Avalanche";
    case 23: return "Low Temperature";
    case 24: return "Frost";
    case 25: return "Ice Accretion";
    case 26: return "Wet Snow";
    default: return nullptr;
  }
}

int warningKindSortPriority(int code) {
  // KIND_SORT_PRIORITY (line 545); unknown = 99 (line 4191 default).
  int level = warningLevelFromCode(code);
  if (level == 5) return 1;
  if (level == 4) return 2;
  if (level == 3) return 3;
  if (code == 0) return 6;
  if (code == 27) return 5;
  if (level == 2) return 4;
  return 99;
}

namespace {
// MONITORED_AREAS (lines 308-462), extracted mechanically; the
// Japanese names are not needed for rendering and are not carried.
const WeatherAreaInfo kWeatherAreas[] = {
  {11000, "Soya Region, HOKKAIDO", 11000},
  {12010, "Kamikawa Region, HOKKAIDO", 12000},
  {12020, "Rumoi Region, HOKKAIDO", 12000},
  {13010, "Abashiri Region, HOKKAIDO", 13000},
  {13020, "Kitami Region, HOKKAIDO", 13000},
  {13030, "Mombetsu Region, HOKKAIDO", 13000},
  {14010, "Nemuro Region, HOKKAIDO", 14100},
  {14020, "Kushiro Region, HOKKAIDO", 14100},
  {14030, "Tokachi Region, HOKKAIDO", 14030},
  {15010, "Iburi Region, HOKKAIDO", 15000},
  {15020, "Hidaka Region, HOKKAIDO", 15000},
  {16010, "Ishikari Region, HOKKAIDO", 16000},
  {16020, "Sorachi Region, HOKKAIDO", 16000},
  {16030, "Shiribeshi Region, HOKKAIDO", 16000},
  {17010, "Oshima Region, HOKKAIDO", 17000},
  {17020, "Hiyama Region, HOKKAIDO", 17000},
  {20010, "Tsugaru AOMORI", 20000},
  {20020, "Shimokita AOMORI", 20000},
  {20030, "Sanpachi-Kamikita AOMORI", 20000},
  {30010, "Inland IWATE", 30000},
  {30020, "Northern Coast IWATE", 30000},
  {30030, "Southern Coast IWATE", 30000},
  {40010, "Eastern MIYAGI", 40000},
  {40020, "Western MIYAGI", 40000},
  {50010, "Coastal AKITA", 50000},
  {50020, "Inland AKITA", 50000},
  {60010, "Murayama YAMAGATA", 60000},
  {60020, "Okitama YAMAGATA", 60000},
  {60030, "Shonai YAMAGATA", 60000},
  {60040, "Mogami YAMAGATA", 60000},
  {70010, "Nakadori FUKUSHIMA", 70000},
  {70020, "Hamadori FUKUSHIMA", 70000},
  {70030, "Aizu FUKUSHIMA", 70000},
  {80010, "Northern IBARAKI", 80000},
  {80020, "Southern IBARAKI", 80000},
  {90010, "Southern TOCHIGI", 90000},
  {90020, "Northern TOCHIGI", 90000},
  {100010, "Southern GUNMA", 100000},
  {100020, "Northern GUNMA", 100000},
  {110010, "Southern SAITAMA", 110000},
  {110020, "Northern SAITAMA", 110000},
  {110030, "Chichibu SAITAMA", 110000},
  {120010, "Northwestern CHIBA", 120000},
  {120020, "Northeastern CHIBA", 120000},
  {120030, "Southern CHIBA", 120000},
  {130010, "Tokyo Region, TOKYO", 130000},
  {130020, "Izu Islands North, TOKYO", 130000},
  {130030, "Izu Islands South, TOKYO", 130000},
  {130040, "Ogasawara Islands, TOKYO", 130000},
  {140010, "Eastern KANAGAWA", 140000},
  {140020, "Western KANAGAWA", 140000},
  {150010, "Kaetsu NIIGATA", 150000},
  {150020, "Chuetsu NIIGATA", 150000},
  {150030, "Joetsu NIIGATA", 150000},
  {150040, "Sado NIIGATA", 150000},
  {160010, "Eastern TOYAMA", 160000},
  {160020, "Western TOYAMA", 160000},
  {170010, "Kaga ISHIKAWA", 170000},
  {170020, "Noto ISHIKAWA", 170000},
  {180010, "Reihoku FUKUI", 180000},
  {180020, "Reinan FUKUI", 180000},
  {190010, "Central/Western YAMANASHI", 190000},
  {190020, "Eastern/Fuji Five Lakes YAMANASHI", 190000},
  {200010, "Northern NAGANO", 200000},
  {200020, "Central NAGANO", 200000},
  {200030, "Southern NAGANO", 200000},
  {210010, "Mino GIFU", 210000},
  {210020, "Hida GIFU", 210000},
  {220010, "Central SHIZUOKA", 220000},
  {220020, "Izu SHIZUOKA", 220000},
  {220030, "Eastern SHIZUOKA", 220000},
  {220040, "Western SHIZUOKA", 220000},
  {230010, "Western AICHI", 230000},
  {230020, "Eastern AICHI", 230000},
  {240010, "North/Central MIE", 240000},
  {240020, "Southern MIE", 240000},
  {250010, "Southern SHIGA", 250000},
  {250020, "Northern SHIGA", 250000},
  {260010, "Southern KYOTO", 260000},
  {260020, "Northern KYOTO", 260000},
  {270000, "OSAKA", 270000},
  {280010, "Southern HYOGO", 280000},
  {280020, "Northern HYOGO", 280000},
  {290010, "Northern NARA", 290000},
  {290020, "Southern NARA", 290000},
  {300010, "Northern WAKAYAMA", 300000},
  {300020, "Southern WAKAYAMA", 300000},
  {310010, "Eastern TOTTORI", 310000},
  {310020, "Central/Western TOTTORI", 310000},
  {320010, "Eastern SHIMANE", 320000},
  {320020, "Western SHIMANE", 320000},
  {320030, "Oki SHIMANE", 320000},
  {330010, "Southern OKAYAMA", 330000},
  {330020, "Northern OKAYAMA", 330000},
  {340010, "Southern HIROSHIMA", 340000},
  {340020, "Northern HIROSHIMA", 340000},
  {360010, "Northern TOKUSHIMA", 360000},
  {360020, "Southern TOKUSHIMA", 360000},
  {370000, "KAGAWA", 370000},
  {380010, "Chuyo EHIME", 380000},
  {380020, "Toyo EHIME", 380000},
  {380030, "Nanyo EHIME", 380000},
  {390010, "Central KOCHI", 390000},
  {390020, "Eastern KOCHI", 390000},
  {390030, "Western KOCHI", 390000},
  {350010, "Western YAMAGUCHI", 350000},
  {350020, "Central YAMAGUCHI", 350000},
  {350030, "Eastern YAMAGUCHI", 350000},
  {350040, "Northern YAMAGUCHI", 350000},
  {400010, "Fukuoka Region FUKUOKA", 400000},
  {400020, "Kitakyushu Region FUKUOKA", 400000},
  {400030, "Chikuho FUKUOKA", 400000},
  {400040, "Chikugo FUKUOKA", 400000},
  {410010, "Southern SAGA", 410000},
  {410020, "Northern SAGA", 410000},
  {420010, "Southern NAGASAKI", 420000},
  {420020, "Northern NAGASAKI", 420000},
  {420030, "Iki/Tsushima, NAGASAKI", 420000},
  {420040, "Goto Islands, NAGASAKI", 420000},
  {430010, "Kumamoto Region KUMAMOTO", 430000},
  {430020, "Aso Region KUMAMOTO", 430000},
  {430030, "Amakusa/Ashikita Region KUMAMOTO", 430000},
  {430040, "Kuma Region KUMAMOTO", 430000},
  {440010, "Central OITA", 440000},
  {440020, "Northern OITA", 440000},
  {440030, "Western OITA", 440000},
  {440040, "Southern OITA", 440000},
  {450010, "Southern Plains MIYAZAKI", 450000},
  {450020, "Northern Plains MIYAZAKI", 450000},
  {450030, "Southern Mountains MIYAZAKI", 450000},
  {450040, "Northern Mountains MIYAZAKI", 450000},
  {460010, "Satsuma Region, KAGOSHIMA", 460100},
  {460020, "Osumi Region, KAGOSHIMA", 460100},
  {460030, "Tanegashima-Yakushima Region, KAGOSHIMA", 460100},
  {460040, "Amami Region, KAGOSHIMA", 460040},
  {471010, "Central/Southern Main Island, OKINAWA", 471000},
  {471020, "Northern Main Island, OKINAWA", 471000},
  {471030, "Kumejima, OKINAWA", 471000},
  {472000, "Daito Islands, OKINAWA", 472000},
  {473000, "Miyako Islands, OKINAWA", 473000},
  {474010, "Ishigakijima Region, OKINAWA", 474000},
  {474020, "Yonagunijima Region, OKINAWA", 474000},
};
}  // namespace

bool weatherAreaEn(uint32_t area_code, const char** en, uint32_t* url_code) {
  for (const auto& a : kWeatherAreas)
    if (a.code == area_code) {
      if (en) *en = a.en;
      if (url_code) *url_code = a.url_code;
      return true;
    }
  return false;
}

bool weatherAreaNameEn(uint32_t area_code, std::string& en,
                       uint32_t& office_code) {
  // 7-digit standard-area form carries a trailing zero digit
  // (0500000, 0500100); the monitored table is 5/6-digit.
  uint32_t code = area_code;
  // Numeric parsing drops the leading zero (0500000 -> 500000),
  // so also try code/10 when the exact code is not in the table.
  if (code >= 100000 && code % 10 == 0) {
    const char* probe = nullptr;
    uint32_t probe_office = 0;
    bool exact = weatherAreaEn(code, &probe, &probe_office);
    bool office_exact = false;
    for (const auto& a : kWeatherAreas)
      if (a.url_code == code) office_exact = true;
    if (!exact && !office_exact) code /= 10;
  }
  const char* sub = nullptr;
  if (weatherAreaEn(code, &sub, &office_code) && sub) {
    en = sub;
    return true;
  }
  // Office/prefecture code: derive the prefecture name from a
  // subdivision of that office ("Coastal AKITA" -> "AKITA",
  // "Soya Region, HOKKAIDO" -> "HOKKAIDO", "OSAKA" -> "OSAKA").
  for (const auto& a : kWeatherAreas) {
    if (a.url_code != code) continue;
    std::string name = a.en;
    size_t comma = name.rfind(", ");
    size_t space = name.rfind(' ');
    if (comma != std::string::npos) name = name.substr(comma + 2);
    else if (space != std::string::npos) name = name.substr(space + 1);
    en = name;
    office_code = code;
    return true;
  }
  return false;
}

NetMessage renderTornadoAdvisory(uint32_t area_code,
                                 const std::string& when,
                                 const std::string& valid_hhmm,
                                 bool sighting) {
  NetMessage msg;
  msg.dc = 10;
  msg.source_tag = "JMA";
  msg.is_update = sighting;
  std::string area_en;
  uint32_t office = 0;
  bool known = weatherAreaNameEn(area_code, area_en, office);
  if (!known) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "(code %07u)", area_code);
    area_en = buf;
  }
  std::string since = when.size() >= 16 ? when.substr(11, 5) : "";
  std::string body = "[WX] <Lv.3> " + area_en + " (Tornado advisory";
  if (sighting) body += ", sighting reported";
  if (!since.empty()) body += " since " + since;
  body += ")";
  if (!valid_hhmm.empty()) body += " | Valid until " + valid_hhmm;
  int prio = 5;  // weather rank; pipeline maps to queue priority
  msg.lines = {{"[[TORNADO ADVISORY]] " + when, prio}, {body, prio}};
  if (known && office) {
    std::string subject = weatherSubject(office, "tornado");
    msg.cross.add(subject, "level", "3");
    if (sighting) msg.cross.add(subject, "sighting", "1");
  }
  return msg;
}

const WeatherAreaInfo* weatherAreas(std::size_t& count) {
  count = sizeof(kWeatherAreas) / sizeof(kWeatherAreas[0]);
  return kWeatherAreas;
}

const char* volcanoLevelLabel(int level) {
  // _volcano_level_label (line 4753); unknown level falls back to
  // "Lv.<n>" there, handled by caller via this returning nullptr.
  switch (level) {
    case 1: return "NORMAL";
    case 2: return "DO NOT APPROACH CRATER";
    case 3: return "DO NOT APPROACH VOLCANO";
    case 4: return "PREPARE TO EVACUATE";
    case 5: return "EVACUATE";
    default: return nullptr;
  }
}

const char* riverLevelLabel(int level) {
  // _RIVER_FLOOD_LEVEL_LABEL (line 588)
  switch (level) {
    case 5: return "EMERGENCY";
    case 4: return "URGENT";
    case 3: return "WARNING";
    case 2: return "ADVISORY";
    default: return "";
  }
}

namespace {
std::string volcanoLabel(int level) {
  const char* s = volcanoLevelLabel(level);
  return s ? s : "Lv." + std::to_string(level);
}

// Direction table _DIRECTION_EN (line 535).
std::string directionEn(const std::string& jp) {
  static const std::pair<const char*, const char*> kDirs[] = {
      {"北", "N"}, {"北北東", "NNE"}, {"北東", "NE"}, {"東北東", "ENE"},
      {"東", "E"}, {"東南東", "ESE"}, {"南東", "SE"}, {"南南東", "SSE"},
      {"南", "S"}, {"南南西", "SSW"}, {"南西", "SW"}, {"西南西", "WSW"},
      {"西", "W"}, {"西北西", "WNW"}, {"北西", "NW"}, {"北北西", "NNW"},
      {"なし", ""},
  };
  for (auto& d : kDirs)
    if (jp == d.first) return d.second;
  return jp;
}

std::string twoDigit(int code) {
  char buf[16];
  std::snprintf(buf, sizeof(buf), "%02d", code);
  return buf;
}

std::string warningKindEnOrMarker(int code) {
  const char* en = warningKindEn(code);
  if (en) return en;
  int lv = warningLevelFromCode(code);
  const char* label = lv >= 5   ? "UNK EMERGENCY WARNING"
                      : lv == 4 ? "UNK URGENT WARNING"
                      : lv == 3 ? "UNK WARNING"
                                : "UNK ADVISORY";
  return std::string(label) + " (code:" + twoDigit(code) + ")";
}
}  // namespace

// ---- dictionary name resolution ----------------------------------------

std::optional<std::string> NetRenderer::dictEn(const char* section,
                                               const std::string& key) const {
  if (!dict_ || key.empty()) return std::nullopt;
  auto e = dict_->find_key(std::string(section) + "/" + key);
  if (!e || e->en_null) return std::nullopt;
  std::string en(e->en);
  if (en.empty()) return std::nullopt;
  return en;  // Japanese value flows as-is
}

std::string NetRenderer::prefEn(const std::string& pref_jp) const {
  if (pref_jp.empty()) return "";
  if (auto en = dictEn("pref", pref_jp)) return *en;
  return pref_jp;  // unknown: Japanese as-is
}

std::string NetRenderer::epicenterEn(const std::string& name_jp) const {
  return epicenterEnDepth(name_jp, 0);
}

std::string NetRenderer::epicenterEnDepth(const std::string& name_jp,
                                          int depth) const {
  if (name_jp.empty()) return "";
  // Wolfx jma_eqlist uses "震源 調査中" for a preliminary report whose
  // hypocenter is not yet determined (2026-12-18 21:55, sent as
  // "(untranslated)").  Fixed form, matching the P2P empty-name
  // rendering; also registered in jpeq_dict epicenter.
  if (name_jp == "震源 調査中" || name_jp == "震源調査中" ||
      name_jp == "調査中" || name_jp == "不明")
    return "Undetermined";
  // normalization (line 959): English value is the answer; a
  // Japanese value is the canonical key.  The compiled dictionary
  // keeps only English values, so canonical == name in practice.
  if (auto en = dictEn("normalization", name_jp)) return *en;
  for (const char* sec : {"local", "epicenter", "sea_area", "pref"})
    if (auto en = dictEn(sec, name_jp)) return *en;
  // Suffix rules (line 935), order as in Python.
  if (depth < 4) {
    struct Rule { const char* suffix; const char* affix; bool prefix; };
    static const Rule kRules[] = {
        {"南方沖", "Off South of ", true}, {"北方沖", "Off North of ", true},
        {"東方沖", "Off East of ", true}, {"西方沖", "Off West of ", true},
        {"南東沖", "Off Southeast of ", true},
        {"北東沖", "Off Northeast of ", true},
        {"南西沖", "Off Southwest of ", true},
        {"北西沖", "Off Northwest of ", true},
        {"沖", "Off ", true}, {"沿岸", " Coast", false},
        {"湾", " Bay", false}, {"灘", " Sea", false},
        {"海峡", " Strait", false}, {"半島", " Peninsula", false},
        {"島", " Island", false}, {"列島", " Islands", false},
        {"近海", "Near ", true}, {"付近", "Near ", true},
    };
    for (const auto& r : kRules) {
      size_t slen = std::strlen(r.suffix);
      if (name_jp.size() > slen &&
          name_jp.compare(name_jp.size() - slen, slen, r.suffix) == 0) {
        std::string base = name_jp.substr(0, name_jp.size() - slen);
        std::string base_en = epicenterEnDepth(base, depth + 1);
        if (!base_en.empty() && base_en != kMarker &&
            !containsJapanese(base_en))
          return r.prefix ? r.affix + base_en : base_en + r.affix;
      }
    }
  }
  if (!containsJapanese(name_jp)) return name_jp;
  return name_jp;  // unknown: Japanese as-is, recorded for dictionary
}

std::string NetRenderer::seaAreaEn(const std::string& name_jp) const {
  if (auto en = dictEn("sea_area", name_jp)) return *en;
  return epicenterEn(name_jp);  // _area_en (line 1500)
}

// Defined below, after namedEntry/riverEntry (anonymous namespace).

std::string NetRenderer::townEn(const std::string& town_jp,
                                const std::string& pref_jp) const {
  // town_to_romaji (line 1001), minus the registration side effects.
  if (town_jp.empty()) return pref_jp.empty() ? "" : prefEn(pref_jp);
  if (auto en = dictEn("normalization", town_jp)) return *en;
  if (auto en = dictEn("local", town_jp)) return *en;
  if (auto en = dictEn("obs_point", town_jp)) return *en;
  static const char* kFacility[] = {
      "小学校", "中学校", "高等学校", "高校", "大学", "短期大学", "短大",
      "公民館", "役場", "役所", "市役所", "町役場", "村役場", "振興局",
      "消防署", "警察署", "病院", "診療所", "保健所", "青年会館",
      "体育館", "図書館", "市民センター", "住民センター", "合同庁舎",
      "防災センター", "支所", "出張所", "事務所", "気象台", "測候所",
      "観測所",
  };
  for (const char* suf : kFacility) {
    size_t slen = std::strlen(suf);
    if (town_jp.size() > slen &&
        town_jp.compare(town_jp.size() - slen, slen, suf) == 0) {
      std::string stripped = town_jp.substr(0, town_jp.size() - slen);
      if (auto en = dictEn("local", stripped)) return *en;
      if (auto en = dictEn("obs_point", stripped)) return *en;
      break;  // Python strips the first matching suffix only
    }
  }
  // Prefecture shorthand expansion (line 911): 青森 -> 青森県 etc.
  static const std::pair<const char*, const char*> kShort[] = {
      {"北海", "北海道"}, {"青森", "青森県"}, {"岩手", "岩手県"},
      {"宮城", "宮城県"}, {"秋田", "秋田県"}, {"山形", "山形県"},
      {"福島", "福島県"}, {"茨城", "茨城県"}, {"栃木", "栃木県"},
      {"群馬", "群馬県"}, {"埼玉", "埼玉県"}, {"千葉", "千葉県"},
      {"東京", "東京都"}, {"神奈川", "神奈川県"}, {"新潟", "新潟県"},
      {"富山", "富山県"}, {"石川", "石川県"}, {"福井", "福井県"},
      {"山梨", "山梨県"}, {"長野", "長野県"}, {"岐阜", "岐阜県"},
      {"静岡", "静岡県"}, {"愛知", "愛知県"}, {"三重", "三重県"},
      {"滋賀", "滋賀県"}, {"京都", "京都府"}, {"大阪", "大阪府"},
      {"兵庫", "兵庫県"}, {"奈良", "奈良県"}, {"和歌山", "和歌山県"},
      {"鳥取", "鳥取県"}, {"島根", "島根県"}, {"岡山", "岡山県"},
      {"広島", "広島県"}, {"山口", "山口県"}, {"徳島", "徳島県"},
      {"香川", "香川県"}, {"愛媛", "愛媛県"}, {"高知", "高知県"},
      {"福岡", "福岡県"}, {"佐賀", "佐賀県"}, {"長崎", "長崎県"},
      {"熊本", "熊本県"}, {"大分", "大分県"}, {"宮崎", "宮崎県"},
      {"鹿児島", "鹿児島県"}, {"沖縄", "沖縄県"},
  };
  for (auto& s : kShort) {
    size_t slen = std::strlen(s.first);
    if (town_jp.compare(0, slen, s.first) == 0 &&
        town_jp.compare(0, std::strlen(s.second), s.second) != 0) {
      std::string expanded = s.second + town_jp.substr(slen);
      if (auto en = dictEn("obs_point", expanded)) return *en;
      break;
    }
  }
  for (const char* sec : {"epicenter", "sea_area", "pref"})
    if (auto en = dictEn(sec, town_jp)) return *en;
  if (!pref_jp.empty()) return prefEn(pref_jp);  // line 1023
  return town_jp;
}

namespace {
// River/volcano dictionary entries carry aux pref (and code).
struct NamedEntry {
  std::string en;
  std::string pref;
  std::optional<int> code;
  bool found = false;
};

NamedEntry namedEntry(const Dictionary* dict, const char* section,
                      const std::string& key) {
  NamedEntry out;
  if (!dict || key.empty()) return out;
  auto e = dict->find_key(std::string(section) + "/" + key);
  if (!e) return out;
  out.found = true;
  if (!e->en_null) out.en = std::string(e->en);
  if (auto p = e->aux_get("pref")) out.pref = std::string(*p);
  if (auto c = e->aux_get("code")) {
    try { out.code = std::stoi(std::string(*c)); } catch (...) {}
  }
  return out;
}

NamedEntry riverEntry(const Dictionary* dict, const std::string& name_jp,
                      const std::string& pref_jp) {
  // _find_river_entry (line 844): exact, else prefecture-qualified
  // key "name（pref）".  Python also enumerates candidates to pick a
  // unique one; the compiled Dictionary has no iteration API, so a
  // same-name river without pref_jp renders as the marker instead
  // of guessing (documented gap).
  std::string name = name_jp;
  // _normalize_river_name (line 835): full-width space -> space.
  for (size_t pos = 0; (pos = name.find("　", pos)) != std::string::npos;)
    name.replace(pos, 3, " ");
  auto exact = namedEntry(dict, "river_names", name);
  if (exact.found) return exact;
  if (!pref_jp.empty()) {
    auto qualified =
        namedEntry(dict, "river_names", name + "（" + pref_jp + "）");
    if (qualified.found) return qualified;
  }
  return NamedEntry{};
}

std::string volcanoWarningTypeEn(const std::string& jp) {
  // _translate_volcano_warning_type (line 4741) over the fixed
  // volcano_warning_types table (line 697).  Python NFKC-normalizes;
  // the relevant fold here is full-width parentheses.
  std::string norm = jp;
  for (size_t pos = 0; (pos = norm.find("（", pos)) != std::string::npos;)
    norm.replace(pos, 3, "(");
  for (size_t pos = 0; (pos = norm.find("）", pos)) != std::string::npos;)
    norm.replace(pos, 3, ")");
  static const std::pair<const char*, const char*> kTypes[] = {
      {"噴火警報(居住地域)", "Eruption Warning (Residential Areas)"},
      {"噴火警報(火口周辺)", "Eruption Warning (Crater Vicinity)"},
      {"噴火警報(周辺海域)", "Eruption Warning (Offshore)"},
      {"噴火予報", "Eruption Forecast"},
      {"噴火速報", "Eruption Flash Report"},
      {"噴火警報", "Eruption Warning"},
      {"火山の状況に関する解説情報", "Volcano Activity Commentary"},
  };
  for (auto& t : kTypes)
    if (norm == t.first) return t.second;
  if (jp.empty()) return "";
  return jp;
}
}  // namespace

std::string NetRenderer::volcanoEn(const std::string& name_jp) const {
  auto entry = namedEntry(dict_, "volcano_names", name_jp);
  return entry.en.empty() ? name_jp : entry.en;
}

std::string NetRenderer::riverEn(const std::string& name_jp,
                                 const std::string& pref_jp) const {
  auto entry = riverEntry(dict_, name_jp, pref_jp);
  return entry.en.empty() ? name_jp : entry.en;
}


// ---- EEW ----------------------------------------------------------------

std::string NetRenderer::eewDetailSummary(const EewEvent& ev) const {
  // parts[1:] joined " | " (line 1997), quoted by cancellations.
  std::vector<std::string> parts;
  if (!ev.hypocenterName.empty()) parts.push_back(epicenterEn(ev.hypocenterName));
  parts.push_back(magnitudePart(ev.magnitude, ev.magnitudeOver10));
  if (ev.maxScale > 0)
    parts.push_back(std::string("I:") + scaleToLabel(ev.maxScale));
  parts.push_back(depthPart(ev.depthKm, ev.depthVeryShallow, ev.depthOver500));
  if (validCoords(ev.latitude, ev.longitude))
    parts.push_back(coordPart(*ev.latitude, *ev.longitude));
  return join(parts, " | ");
}

namespace {
// Canonical EEW identity (cross_key.h): origin minute + epicenter
// code subject, magnitude + max-intensity facets.  Without a
// parseable origin time the subject falls back to the event id,
// which dedups network repeats only -- a satellite Dc1 copy then
// still emits (documented in dedup-gap-resolution-v0.1.md).
CrossIdentity eewCrossIdentity(const EewEvent& ev) {
  CrossIdentity id;
  std::string subject;
  auto epoch = parseTimeToEpoch(ev.originTimeKey);
  if (!epoch && !ev.originTimeDisplay.empty())
    epoch = parseTimeToEpoch(ev.originTimeDisplay);
  if (epoch) {
    // Unknown-hypocenter spellings differ per source (empty /
    // investigating); normalize so preliminary copies collide.
    std::string name = ev.hypocenterName;
    if (name.find("調査中") != std::string::npos || name == "不明")
      name.clear();
    subject = eewSubject(utcMinuteKeyFromEpoch(*epoch),
                         epicenterCodeForName(name), name);
  } else if (!ev.eventId.empty()) {
    subject = "eew|net|" + ev.eventId;
  } else {
    return id;
  }
  if (ev.isCancel) {
    id.clear_subjects = true;
    id.add(subject, "state", "cancelled");
  } else {
    id.add(subject, "hypo",
           magnitudeFacetValue(ev.magnitude, ev.magnitudeOver10));
    id.add(subject, "int", intensityFacetValueFromScale(ev.maxScale));
    // Python handle_eew: same event id + serial is a duplicate,
    // a new serial is an update and sends even when magnitude /
    // intensity are unchanged.  The serial facet makes the
    // cross arbiter see that update -- but only from serial 2:
    // serial 1 is the first report, equivalent to the satellite
    // Dc1 copy (which carries no serial), so a serial facet on
    // #1 made DCR-first -> P2P #1 emit as a duplicate
    // (cross_dedup_test failure, 2026-12-19).
    if (ev.serial && *ev.serial > 1)
      id.add(subject, "serial", std::to_string(*ev.serial));
  }
  return id;
}
}  // namespace

NetMessage NetRenderer::renderEew(const EewEvent& ev, const RenderOptions& opt,
                                  const std::string& previous_summary) const {
  NetMessage msg;
  msg.dc = 1;
  msg.source_tag =
      ev.source == EewSource::kWolfx ? "WFX" : "P2P";
  msg.cross = eewCrossIdentity(ev);
  auto keys = eewKeys(ev, opt.key_hints);
  msg.content_key = keys.content_key;
  msg.subject_key = keys.subject_key;
  if (ev.isCancel) {
    // Lines 1891-1892.  Cancellation is an update: always emits.
    msg.is_update = true;
    std::string line = "[EEW] <CANCELLED>";
    if (!previous_summary.empty()) line += " " + previous_summary;
    addLine(msg, line, 2);
    finish(msg, opt);
    return msg;
  }
  // Report number: Python uses serial, else a per-event counter
  // (line 1923).  The counter is gate state, not renderer state;
  // without a serial the tag is "[EEW]" (documented difference).
  bool is_first = ev.serial && *ev.serial == 1;
  std::string tag = ev.serial ? "[EEW #" + std::to_string(*ev.serial) + "]"
                              : "[EEW]";
  std::vector<std::string> parts;
  if (!ev.hypocenterName.empty()) parts.push_back(epicenterEn(ev.hypocenterName));
  parts.push_back(magnitudePart(ev.magnitude, ev.magnitudeOver10));
  if (ev.maxScale > 0)
    parts.push_back(std::string("I:") + scaleToLabel(ev.maxScale));
  parts.push_back(depthPart(ev.depthKm, ev.depthVeryShallow, ev.depthOver500));
  if (validCoords(ev.latitude, ev.longitude))
    parts.push_back(coordPart(*ev.latitude, *ev.longitude));
  std::string line;
  if (is_first && !ev.originTimeDisplay.empty())
    line = tag + " " + ev.originTimeDisplay + " | " + join(parts, " | ");
  else
    line = tag + " " + join(parts, " | ");  // net separators spaced (2026-12-17)
  addLine(msg, line, 2);
  if (opt.include_map_url && validCoords(ev.latitude, ev.longitude)) {
    // Lines 1983-2038: first-send map URL (caller decides "first").
    addLine(msg,
            tag + " Epicenter Map URL https://jpeqtx.github.io/map/"
                  "map.html?lat=" +
                fmt("%.1f", *ev.latitude) + "&lng=" + fmt("%.1f", *ev.longitude) +
                "&type=ep",
            2);
  }
  finish(msg, opt);
  return msg;
}

// ---- earthquake ---------------------------------------------------------

NetMessage NetRenderer::renderEq(const EqReport& eq,
                                 const RenderOptions& opt) const {
  NetMessage msg;
  msg.dc = 2;
  msg.cross = eq.cross;
  auto keys = eqKeys(opt.key_hints, false);
  msg.content_key = keys.content_key;
  msg.subject_key = keys.subject_key;
  std::string epi = epicenterEn(eq.hypocenter_name_jp);
  if (eq.cancelled) {
    // Line 2170: fixed cancellation form, only when input says so.
    msg.is_update = true;
    std::string line = "[[EARTHQUAKE]] <CANCELLED>";
    if (!epi.empty()) line += " " + epi;
    addLine(msg, line, 4);
    finish(msg, opt);
    return msg;
  }
  if (epi.empty()) epi = "Undetermined";  // line 2189
  bool has_full = eq.magnitude && eq.latitude && eq.longitude &&
                  (eq.depth_km || eq.depth_very_shallow || eq.depth_over500);
  std::string header_tag;
  if (eq.correction) header_tag = " <CORRECTION>";
  else if (eq.issue_type == "Foreign") header_tag = " [DISTANT]";
  else if (eq.issue_type == "Destination") header_tag = " [HYPOCENTER]";
  else if (!has_full || eq.preliminary ||
           eq.issue_type == "ScalePrompt")
    header_tag = " [PRELIM]";
  else header_tag = " [FINAL]";  // lines 2219-2224
  msg.is_update = eq.correction;
  std::string time_str = parseTimeTruncate(eq.time_display);
  // Line 2233.  (Python's eew_tag is always empty here: eew_lock is
  // cleared at line 2183 before _eew_tag is read at 2188.)
  addLine(msg, "[[EARTHQUAKE]] " + time_str + " " + epi + header_tag, 4);
  std::vector<std::string> num;
  num.push_back(magnitudePart(eq.magnitude, eq.magnitude_over10));
  // Distant / hypocenter-only reports carry maxScale -1: omit the
  // intensity instead of printing a fabricated I:0 / I:?.
  if (eq.max_scale > 0)
    num.push_back(std::string("I:") + scaleToLabel(eq.max_scale));
  num.push_back(depthPart(eq.depth_km, eq.depth_very_shallow,
                          eq.depth_over500));
  if (validCoords(eq.latitude, eq.longitude))
    num.push_back(coordPart(*eq.latitude, *eq.longitude));
  addLine(msg, "[EQ] " + epi + " | " + join(num, " | "), 4);  // line 2279
  if (opt.include_map_url && validCoords(eq.latitude, eq.longitude)) {
    std::string url = "https://jpeqtx.github.io/map/map.html?lat=" +
                      fmt("%.1f", *eq.latitude) +
                      "&lng=" + fmt("%.1f", *eq.longitude) + "&type=ep";
    if (eq.magnitude && *eq.magnitude >= 0)
      url += "&mag=" + fmt("%.1f", *eq.magnitude);  // line 2296
    addLine(msg, "[EQ] Epicenter Map URL " + url, 4);
  }
  if (!eq.points.empty()) {
    const EqPoint* best = &eq.points[0];
    for (const auto& p : eq.points)
      if (p.scale > best->scale) best = &p;
    std::string tail;
    if (!best->addr_jp.empty()) tail = townEn(best->addr_jp, best->pref_jp);
    else if (!best->pref_jp.empty()) tail = prefEn(best->pref_jp);
    else tail = "Undetermined";
    addLine(msg, "[EQ] Max:" + tail + " I:" + scaleToLabel(best->scale),
            4);  // line 2308
    // FELT AREA (line 2130): per-prefecture max, scale >= 10,
    // descending; ties keep first-seen order (Python dict order).
    std::vector<std::pair<std::string, int>> pref_max;
    for (const auto& p : eq.points) {
      if (p.scale < 10) continue;
      auto it = std::find_if(pref_max.begin(), pref_max.end(),
                             [&](const auto& kv) { return kv.first == p.pref_jp; });
      if (it == pref_max.end()) pref_max.push_back({p.pref_jp, p.scale});
      else it->second = std::max(it->second, p.scale);
    }
    if (!pref_max.empty()) {
      std::stable_sort(pref_max.begin(), pref_max.end(),
                       [](const auto& a, const auto& b) {
                         return a.second > b.second;
                       });
      std::vector<std::string> chunks;
      for (auto& kv : pref_max)
        chunks.push_back(prefEn(kv.first) + " " + scaleToLabel(kv.second));
      addLine(msg, "[EQ] FELT AREA: " + join(chunks, " | "), 4);
    }
  }
  if (!eq.event_id.empty() && header_tag == " [FINAL]" &&
      (eq.domestic_tsunami == "None" || eq.no_tsunami_threat))
    addLine(msg, "[EQ] NO TSUNAMI THREAT", 4);  // line 2323
  finish(msg, opt);
  return msg;
}

// ---- tsunami ------------------------------------------------------------

namespace {
int gradeRank(const std::string& grade) {
  // GRADE_RANK (line 1109): MajorWarning 3, Warning 2, Advisory/Watch 1.
  if (grade == "MajorWarning") return 3;
  if (grade == "Warning") return 2;
  if (grade == "Advisory" || grade == "Watch") return 1;
  return 0;
}

std::string gradeLabel(const std::string& grade) {
  if (grade == "MajorWarning") return "MAJOR TSUNAMI WARNING";
  if (grade == "Warning") return "TSUNAMI WARNING";
  if (grade == "Advisory" || grade == "Watch") return "TSUNAMI ADVISORY";
  return grade;
}

std::string tsunamiHeightEn(const std::string& value) {
  // _tsunami_height_en (line 1505)
  if (value.empty()) return "";
  if (value == "巨大" || value == "Huge" || value == "huge")
    return "Height Huge";
  if (value == "高い" || value == "High" || value == "high")
    return "Height High";
  if (value == "-" || value == "不明" || value == "Unknown" ||
      value == "unknown")
    return "Height Unknown";
  std::string text = value;
  while (!text.empty() && (text.back() == 'm' || text.back() == 'M'))
    text.pop_back();
  try {
    size_t used = 0;
    double f = std::stod(text, &used);
    if (used == text.size()) {
      if (f == std::floor(f))
        return "Height " + std::to_string(static_cast<long long>(f)) + " m";
      return "Height " + fmt("%g", f) + " m";
    }
  } catch (...) {}
  return containsJapanese(value) ? "Height Unknown" : "Height " + value;
}
}  // namespace

NetMessage NetRenderer::renderTsunami(const TsunamiReport& ts,
                                      const RenderOptions& opt) const {
  NetMessage msg;
  msg.dc = 5;
  msg.cross = ts.cross;
  auto keys = tsunamiKeys(opt.key_hints, false);
  msg.content_key = keys.content_key;
  msg.subject_key = keys.subject_key;
  if (ts.cancelled) {
    msg.is_update = true;
    addLine(msg, "[[TSUNAMI WR]] <ALL LIFTED>", 3);  // line 1580
    finish(msg, opt);
    return msg;
  }
  auto area_label = [&](const TsunamiArea& ar) {
    std::string name = seaAreaEn(ar.name_jp);
    std::vector<std::string> extras;
    std::string height = tsunamiHeightEn(ar.height);
    if (!height.empty()) extras.push_back(height);
    if (ar.immediate) extras.push_back("Arrival Immediate");
    else if (!ar.arrival.empty()) {
      if (ar.arrival == "到達済み" || ar.arrival == "Already arrived")
        extras.push_back("Already arrived");
      else if (containsJapanese(ar.arrival))
        extras.push_back("Arrival Unknown");
      else
        extras.push_back("Arrival " + ar.arrival);
    }
    return extras.empty() ? name
                          : name + " (" + join(extras, " | ") + ")";
  };
  std::vector<std::string> major, warn, advisory;
  for (const auto& ar : ts.areas) {
    std::string name = area_label(ar);
    if (name.empty()) continue;
    if (ar.grade == "MajorWarning") major.push_back(name);
    else if (ar.grade == "Warning") warn.push_back(name);
    else advisory.push_back(name);  // Watch/Advisory/unknown, line 1545
  }
  if (ts.prev_grades.empty()) {
    std::string header = "[[TSUNAMI WR]] " + ts.now_display;
    std::string epi = epicenterEn(ts.hypocenter_name_jp);
    if (!epi.empty()) {
      header += " | " + epi;
      if (ts.magnitude) {
        double f = *ts.magnitude;
        header += " | M:" + (f == std::floor(f)
                               ? std::to_string(static_cast<long long>(f))
                               : fmt("%.1f", f));
      }
    }
    addLine(msg, header, 3);
    // Spaced separators (2026-12-17): space after bracket too.
    if (!major.empty())
      addLine(msg, "[MAJOR TSUNAMI WARNING] " + join(major, " | "), 3);
    if (!warn.empty())
      addLine(msg, "[TSUNAMI WARNING] " + join(warn, " | "), 3);
    if (!advisory.empty())
      addLine(msg, "[TSUNAMI ADVISORY] " + join(advisory, " | "), 3);
  } else {
    msg.is_update = true;
    // Transitions in prev-grade order, grouped by key (lines
    // 1622-1637); lifted areas after transition groups.
    std::vector<std::pair<std::string, std::vector<std::string>>> groups;
    std::vector<std::string> lifted;
    for (const auto& prev : ts.prev_grades) {
      std::string new_grade;
      for (const auto& ar : ts.areas)
        if (ar.name_jp == prev.first) { new_grade = ar.grade; break; }
      int old_rank = gradeRank(prev.second);
      int new_rank = gradeRank(new_grade);
      std::string en = seaAreaEn(prev.first);
      std::string key;
      if (new_rank > old_rank) key = "U/G: " + gradeLabel(new_grade);
      else if (new_rank < old_rank) {
        if (new_grade.empty()) { lifted.push_back(en); continue; }
        key = "D/G: " + gradeLabel(new_grade);
      } else continue;
      auto it = std::find_if(groups.begin(), groups.end(),
                             [&](const auto& g) { return g.first == key; });
      if (it == groups.end()) groups.push_back({key, {en}});
      else it->second.push_back(en);
    }
    for (auto& g : groups)
      addLine(msg, "[" + g.first + "] " + join(g.second, " | "), 3);
    for (auto& area : lifted)
      addLine(msg, "[TSUNAMI WR] <LIFTED> " + area, 3);
    // Subsequent issue: same spaced form.
    if (!major.empty())
      addLine(msg, "[MAJOR TSUNAMI WARNING] " + join(major, " | "), 3);
    if (!warn.empty())
      addLine(msg, "[TSUNAMI WARNING] " + join(warn, " | "), 3);
    if (!advisory.empty())
      addLine(msg, "[TSUNAMI ADVISORY] " + join(advisory, " | "), 3);
  }
  finish(msg, opt);
  return msg;
}


// ---- weather ------------------------------------------------------------

NetMessage NetRenderer::renderWeatherChanges(
    const std::vector<AreaSendChange>& changes, int64_t now_epoch,
    const RenderOptions& opt) const {
  NetMessage msg;
  msg.dc = 10;
  auto keys = weatherKeys(opt.key_hints);
  msg.content_key = keys.content_key;
  msg.subject_key = keys.subject_key;
  bool first_area = true;
  for (const auto& change : changes) {
    if (change.warningKinds.empty()) continue;
    const char* area_en = nullptr;
    uint32_t url_code = change.areaCode;
    bool known_area = weatherAreaEn(change.areaCode, &area_en, &url_code);
    // Python skips areas outside MONITORED_AREAS (line 4243); the
    // hard rule is never silently drop, so unknown areas render
    // with the visible marker and their own code in the URL.
    std::string child_name = known_area ? area_en : "(code " + std::to_string(change.areaCode) + ")";
    // Old levels by code and by English name (lines 4177-4185).
    auto old_level_for = [&](int code, const std::string& en) {
      for (const auto& old : change.oldWarningKinds)
        if (old.code == code) return warningLevelFromCode(old.code);
      for (const auto& old : change.oldWarningKinds) {
        const char* old_en = warningKindEn(old.code);
        if (old_en && en == old_en) return warningLevelFromCode(old.code);
      }
      return 0;
    };
    std::vector<KindState> sorted = change.warningKinds;
    std::stable_sort(sorted.begin(), sorted.end(),
                     [](const KindState& a, const KindState& b) {
                       int pa = warningKindSortPriority(a.code);
                       int pb = warningKindSortPriority(b.code);
                       if (pa != pb) return pa < pb;
                       return a.code < b.code;
                     });
    // Headline level first: a kind at the headline level needs
    // no L:n inside the parentheses (<Lv.n> already says it);
    // a lower-level kind in the same line keeps its L:n, since
    // the headline does not carry it (2026-12-17, YNGMT).
    bool has_emergency = false, has_urgent = false;
    for (const auto& kind : change.warningKinds) {
      if (warningLevelFromCode(kind.code) == 5) has_emergency = true;
      if (warningLevelFromCode(kind.code) == 4) has_urgent = true;
    }
    int max_level = has_emergency ? 5 : has_urgent ? 4 : 3;
    std::vector<std::string> since_parts;
    std::vector<std::string> seen_names;
    for (const auto& kind : sorted) {
      std::string en = warningKindEnOrMarker(kind.code);
      int new_lv = warningLevelFromCode(kind.code);
      int old_lv = old_level_for(kind.code, en);
      std::string level_prefix =
          (old_lv > 0 && old_lv != new_lv)
              ? "L:" + std::to_string(old_lv) + "->" +
                    std::to_string(new_lv) + " "
              : (new_lv < max_level
                     ? "L:" + std::to_string(new_lv) + " "
                     : "");
      std::string since = kind.issuedEpoch != 0
                              ? formatJst(kind.issuedEpoch, false)
                              : formatJst(now_epoch, false);
      bool dup = std::find(seen_names.begin(), seen_names.end(), en) !=
                 seen_names.end();
      since_parts.push_back(level_prefix + en +
                            (dup ? "[" + twoDigit(kind.code) + "]" : "") +
                            " since " + since);  // lines 4203-4206
      seen_names.push_back(en);
    }
    std::string combined = join(since_parts, " | ");
    // Cross-path identity (2026-12-17): one facet per kind
    // family in this office, level as value, so a satellite
    // Dc10 special warning for the same office+family collides
    // with this network report (first arrival wins; a level
    // change either way emits again).
    for (const auto& kind : change.warningKinds) {
      std::string family = weatherFamilyFromNetCode(kind.code);
      if (!family.empty())
        msg.cross.add(weatherSubject(url_code, family), "level",
                      std::to_string(warningLevelFromCode(kind.code)));
    }
    // Upgrade/downgrade detection in warningKinds order
    // (lines 4211-4221; D/G tag added 2026-12-17 so a level
    // drop arriving by either path reads <D/G Lv.n>).
    bool is_upgrade = false;
    int upgrade_new_lv = 0;
    bool is_downgrade = false;
    int downgrade_new_lv = 0;
    for (const auto& kind : change.warningKinds) {
      int new_lv = warningLevelFromCode(kind.code);
      int cand = old_level_for(kind.code, warningKindEnOrMarker(kind.code));
      if (cand > new_lv) {
        msg.is_update = true;  // downgrade emits
        if (!is_downgrade) {
          is_downgrade = true;
          downgrade_new_lv = new_lv;
        }
      }
      if (cand > 0 && cand < new_lv) {
        is_upgrade = true;
        upgrade_new_lv = new_lv;
        break;
      }
    }
    std::string level_label =
        has_emergency ? "EMERGENCY" : has_urgent ? "URGENT" : "";
    std::string full_tag;
    if (is_upgrade) {
      msg.is_update = true;
      full_tag = "[WX] <U/G Lv." + std::to_string(upgrade_new_lv) +
                 (level_label.empty() ? "" : " " + level_label) + "> " +
                 child_name + " (" + combined + ")";
    } else if (is_downgrade) {
      full_tag = "[WX] <D/G Lv." + std::to_string(downgrade_new_lv) +
                 (level_label.empty() ? "" : " " + level_label) + "> " +
                 child_name + " (" + combined + ")";
    } else {
      bool is_no_change =
          change.warningKinds.size() == change.oldWarningKinds.size() &&
          std::all_of(change.warningKinds.begin(), change.warningKinds.end(),
                      [&](const KindState& k) {
                        return std::any_of(
                            change.oldWarningKinds.begin(),
                            change.oldWarningKinds.end(),
                            [&](const KindState& o) { return o.code == k.code; });
                      });
      full_tag = std::string("[WX] ") +
                 (is_no_change ? "<N/C Lv." : "<Lv.") +
                 std::to_string(max_level) +
                 (level_label.empty() ? "" : " " + level_label) + "> " +
                 child_name + " (" + combined + ")";
    }
    if (first_area) {
      addLine(msg, "[[WEATHER WARNING]] " + formatJst(now_epoch, true),
              5);  // line 4267
      first_area = false;
    }
    int body_priority = 5;  // rank 5 weather (2026-12-17)
    (void)max_level;
    addLine(msg, full_tag, body_priority);  // line 4279
    char url[160];
    std::snprintf(url, sizeof(url),
                  "[WX] Warning Info URL https://www.jma.go.jp/bosai/"
                  "warning/#area_type=offices&area_code=%06u",
                  url_code);
    addLine(msg, url, body_priority);
  }
  finish(msg, opt);
  return msg;
}

namespace {
std::string titleLine(const char* title, int64_t now_epoch) {
  std::string out = title;
  if (now_epoch > 0) out += " " + formatJst(now_epoch, true);
  return out;
}
}  // namespace

NetMessage NetRenderer::renderWeatherLifted(
    const std::vector<WeatherLiftedArea>& areas,
    const RenderOptions& opt) const {
  NetMessage msg;
  msg.dc = 10;
  msg.is_update = true;  // lifted/downgrade always emits
  bool title_done = false;
  for (const auto& area : areas) {
    const char* area_en = nullptr;
    uint32_t url_code = area.area_code;
    bool known = weatherAreaEn(area.area_code, &area_en, &url_code);
    std::string child_name = known ? area_en : "(code " + std::to_string(area.area_code) + ")";
    std::vector<std::string> parts;
    std::string overall_tag = "LIFTED";
    for (const auto& item : area.items) {
      // Python falls back to the Japanese name here (line 4333);
      // the hard rule replaces that with the UNK marker form.
      std::string en = warningKindEnOrMarker(item.code);
      int old_lv = warningLevelFromCode(item.code);
      std::string level_prefix;
      if (item.downgrade) {
        if (item.newCode) {
          int new_lv = warningLevelFromCode(*item.newCode);
          overall_tag =
              new_lv >= 3 ? "D/G Lv." + std::to_string(new_lv)
                          : "LIFTED D/G";
          level_prefix = "L:" + std::to_string(old_lv) + "->" +
                         std::to_string(new_lv) + " ";
        } else {
          overall_tag = "LIFTED D/G";
          level_prefix = "L:" + std::to_string(old_lv) + "->? ";
        }
      } else {
        level_prefix = "L:" + std::to_string(old_lv) + "->1 ";
      }
      std::string desc = level_prefix + en;
      if (item.issuedEpoch != 0)
        desc += " since " + formatJst(item.issuedEpoch, false);
      if (item.downgrade || isWarningKind(item.code)) parts.push_back(desc);
    }
    if (parts.empty()) continue;
    // Cross-path identity (2026-12-17): lifted/downgraded
    // family level, matching the satellite Dc10 Ar=2 facet.
    for (const auto& item : area.items) {
      std::string family = weatherFamilyFromNetCode(item.code);
      if (family.empty()) continue;
      int value = 1;
      if (item.downgrade && item.newCode)
        value = warningLevelFromCode(*item.newCode);
      msg.cross.add(weatherSubject(url_code, family), "level",
                    std::to_string(value));
    }
    if (!title_done) {
      addLine(msg, titleLine("[[WEATHER WARNING]]", opt.now_epoch), 5);
      title_done = true;
    }
    addLine(msg,
            "[WX] <" + overall_tag + "> " + child_name + " (" +
                join(parts, " | ") + ")",
            5);  // send_text normal [WX] priority (line 6575)
    if (area.current_max_level >= 3) {
      char url[160];
      std::snprintf(url, sizeof(url),
                    "[WX] Warning Info URL https://www.jma.go.jp/bosai/"
                    "warning/#area_type=offices&area_code=%06u",
                    url_code);
      addLine(msg, url, 5);
    }
  }
  finish(msg, opt);
  return msg;
}

// ---- volcano ------------------------------------------------------------

NetMessage NetRenderer::renderVolcano(const VolcanoReport& v,
                                      const RenderOptions& opt) const {
  NetMessage msg;
  msg.dc = 8;
  msg.cross = v.cross;
  auto keys = volcanoKeys(opt.key_hints, false);
  msg.content_key = keys.content_key;
  msg.subject_key = keys.subject_key;
  auto entry = namedEntry(dict_, "volcano_names", v.volcano_name_jp);
  std::string volcano_en = entry.en.empty() ? v.volcano_name_jp : entry.en;
  std::string warning_type_en = volcanoWarningTypeEn(v.warning_type_jp);
  addLine(msg, "[[VOLCANO WR]] " + v.now_display + " | " + volcano_en +
                   " | Level " + std::to_string(v.level),
          6);  // line 4775; normal priority (line 6571 fallthrough)
  std::string tag;
  using C = VolcanoReport::Condition;
  if (v.old_level == 0 || v.condition == C::kNew || v.condition == C::kOther)
    tag = "<Lv." + std::to_string(v.level) + " " + volcanoLabel(v.level) + ">";
  else if (v.condition == C::kRaise)
    tag = "<U/G Lv." + std::to_string(v.level) + " " +
          volcanoLabel(v.level) + ">";
  else if (v.condition == C::kLower)
    tag = v.level <= 2 ? "<LIFTED D/G>"
                       : "<D/G Lv." + std::to_string(v.level) + " " +
                             volcanoLabel(v.level) + ">";
  else if (v.condition == C::kContinue)
    tag = "<N/C Lv." + std::to_string(v.level) + " " +
          volcanoLabel(v.level) + ">";
  else {  // switch
    std::string old_en = v.old_warning_type_jp.empty()
                             ? "Undetermined"
                             : volcanoWarningTypeEn(v.old_warning_type_jp);
    tag = "<SWITCH " + old_en + "->" + warning_type_en + ">";
  }
  if (v.condition == C::kRaise || v.condition == C::kLower ||
      v.condition == C::kSwitch)
    msg.is_update = true;
  std::string level_prefix =
      (v.old_level > 0 && v.old_level != v.level)
          ? "L:" + std::to_string(v.old_level) + "->" +
                std::to_string(v.level) + " "
          : "";  // first/no-change: <Lv.n> tag carries the level
  addLine(msg, "[VOLCANO] " + tag + " " + volcano_en + " (" + level_prefix +
                   warning_type_en + " since " + v.issued_time + ")",
          6);  // line 4797
  addLine(msg, "[VOLCANO] Info URL https://www.jma.go.jp/bosai/volcano/", 6);
  finish(msg, opt);
  return msg;
}

NetMessage NetRenderer::renderVolcanoLifted(const VolcanoLifted& v,
                                            const RenderOptions& opt) const {
  NetMessage msg;
  msg.dc = 8;
  msg.cross = v.cross;
  msg.is_update = true;
  std::vector<std::string> parts;
  std::string overall_tag = "LIFTED";
  for (const auto& item : v.items) {
    if (item.old_level < 2) continue;  // line 4872
    if (item.new_level <= 1) overall_tag = "LIFTED";
    else if (item.new_level == 2) overall_tag = "LIFTED D/G";
    else overall_tag = "D/G Lv." + std::to_string(item.new_level);
    std::string level_prefix =
        item.old_level != item.new_level
            ? "L:" + std::to_string(item.old_level) + "->" +
                  std::to_string(item.new_level) + " "
            : "";
    std::string desc = level_prefix + "Eruption Warning";
    if (!item.issued_time.empty()) desc += " since " + item.issued_time;
    parts.push_back(desc);
  }
  if (!parts.empty()) {
    auto entry = namedEntry(dict_, "volcano_names", v.volcano_name_jp);
    std::string volcano_en = entry.en.empty() ? v.volcano_name_jp : entry.en;
    addLine(msg, titleLine("[[VOLCANO WR]]", opt.now_epoch) + " | " +
                     volcano_en,
            6);
    addLine(msg, "[VOLCANO] <" + overall_tag + "> " + volcano_en + " (" +
                     join(parts, " | ") + ")",
            6);  // line 4893
  }
  finish(msg, opt);
  return msg;
}

// ---- typhoon ------------------------------------------------------------

NetMessage NetRenderer::renderTyphoons(
    const std::vector<TyphoonReport>& tys, const std::string& now_display,
    const RenderOptions& opt) const {
  NetMessage msg;
  msg.dc = 12;
  for (const auto& ty : tys) {
    msg.cross.facets.insert(msg.cross.facets.end(),
                            ty.cross.facets.begin(), ty.cross.facets.end());
    msg.cross.force_emit = msg.cross.force_emit || ty.cross.force_emit;
  }
  auto keys = typhoonKeys(opt.key_hints);
  msg.content_key = keys.content_key;
  msg.subject_key = keys.subject_key;
  if (tys.empty()) return msg;
  addLine(msg, "[[TYPHOON INFO]] " + now_display + " (Q.3h)", 6);  // 5744
  for (const auto& ty : tys) {
    std::string tag = ty.number.empty() ? "[TY]" : "[TY No." + ty.number + "]";
    std::string name_en = ty.name;
    // Transition lines (lines 5861-5948).  Python puts the raw name
    // here (Japanese for a Japanese name); marker per hard rule.
    using T = TyphoonReport::Transition;
    if (ty.transition == T::kNewBirth)
      addLine(msg, tag + " " + name_en + " <NEW BIRTH> since " +
                       ty.transition_since, 6);
    else if (ty.transition == T::kRebirth)
      addLine(msg, tag + " " + name_en + " <REBIRTH> since " +
                       ty.transition_since, 6);
    else if (ty.transition == T::kExtratropical)
      addLine(msg, tag + " " + name_en +
                       " <LIFTED> DOWNGRADED TO EXTRATROPICAL CYCLONE", 6);
    else if (ty.transition == T::kTropicalDepression)
      addLine(msg, tag + " " + name_en +
                       " <LIFTED> DOWNGRADED TO TROPICAL DEPRESSION", 6);
    else if (ty.transition == T::kDissipated)
      addLine(msg, tag + " " + name_en + " <LIFTED> DISSIPATED", 6);
    if (ty.transition != T::kNone) msg.is_update = true;
    // Summary (lines 5635-5676).
    std::vector<std::string> parts;
    parts.push_back(tag + " " + name_en);
    if (!ty.pressure_hpa.empty())
      parts.push_back("Central Pressure:" + ty.pressure_hpa + "hPa");
    if (!ty.max_wind_ms.empty()) {
      std::string wind = "Max Sustained Winds:" + ty.max_wind_ms + "m/s";
      if (!ty.gust_ms.empty()) wind += "(Gust " + ty.gust_ms + "m/s)";
      parts.push_back(wind);
    }
    auto axes_part = [](const char* label,
                        const std::vector<std::pair<std::string, int>>& axes) {
      std::vector<std::string> segs;
      for (auto& a : axes) {
        std::string d = (a.first == "全域" || a.first == "All")
                            ? "All"
                            : directionEn(a.first);
        segs.push_back(d + " " + std::to_string(a.second) + "km");
      }
      return std::string(label) + ":" + join(segs, ", ");
    };
    if (!ty.storm_axes.empty()) parts.push_back(axes_part("Storm", ty.storm_axes));
    if (!ty.gale_axes.empty()) parts.push_back(axes_part("Gale", ty.gale_axes));
    if (validCoords(ty.latitude, ty.longitude)) {
      std::string coord = fmt("%.1f", std::fabs(*ty.latitude)) +
                          (*ty.latitude >= 0 ? "N, " : "S, ") +
                          fmt("%.1f", std::fabs(*ty.longitude)) +
                          (*ty.longitude >= 0 ? "E" : "W");
      parts.push_back("Position:(" + coord + ")");
    }
    std::string dir_en = directionEn(ty.direction_jp);
    if (!dir_en.empty() && !ty.speed_kmh.empty())
      parts.push_back("Movement:" + dir_en + " " + ty.speed_kmh + "km/h");
    std::string summary = join(parts, " | ");
    if (!ty.update_display.empty()) summary += " | Update:" + ty.update_display;
    addLine(msg, summary, 6);
    if (opt.include_map_url && validCoords(ty.latitude, ty.longitude)) {
      std::string params = "lat=" + fmt("%.1f", *ty.latitude) +
                           "&lng=" + fmt("%.1f", *ty.longitude);
      if (!ty.storm_axes.empty()) {
        int mn = ty.storm_axes[0].second;
        for (auto& a : ty.storm_axes) mn = std::min(mn, a.second);
        params += "&storm=" + std::to_string(mn);
      }
      if (!ty.gale_axes.empty()) {
        int mn = ty.gale_axes[0].second;
        for (auto& a : ty.gale_axes) mn = std::min(mn, a.second);
        params += "&gale=" + std::to_string(mn);
      }
      if (!dir_en.empty()) params += "&dir=" + dir_en;
      if (!ty.speed_kmh.empty()) params += "&spd=" + ty.speed_kmh;
      params += "&type=ty";
      addLine(msg, tag + " Position Map URL https://jpeqtx.github.io/map/"
                       "map.html?" + params,
              6);  // line 5768
    }
  }
  finish(msg, opt);
  return msg;
}

// ---- river --------------------------------------------------------------

namespace {
std::string riverLocation(const Dictionary* dict, const std::string& name_jp,
                          const std::string& pref_jp) {
  auto entry = riverEntry(dict, name_jp, pref_jp);
  std::string river_en = entry.en.empty() ? name_jp : entry.en;
  return entry.pref.empty() ? river_en : river_en + ", " + entry.pref;
}
}  // namespace

NetMessage NetRenderer::renderRiver(const RiverReport& r,
                                    const RenderOptions& opt) const {
  NetMessage msg;
  msg.dc = 11;
  msg.cross = r.cross;
  auto keys = riverKeys(opt.key_hints);
  msg.content_key = keys.content_key;
  msg.subject_key = keys.subject_key;
  std::string location = riverLocation(dict_, r.river_name_jp, r.pref_jp);
  std::string label = riverLevelLabel(r.level);
  std::string kind = r.old_level == 0 ? "Lv."
                     : r.old_level < r.level ? "U/G Lv."
                     : r.old_level > r.level ? "D/G Lv."
                                             : "N/C Lv.";
  if (r.old_level != 0 && r.old_level != r.level) msg.is_update = true;
  std::string tag = "<" + kind + std::to_string(r.level) +
                    (label.empty() ? "" : " " + label) + ">";
  std::string level_prefix =
      (r.old_level > 0 && r.old_level != r.level)
          ? "L:" + std::to_string(r.old_level) + "->" +
                std::to_string(r.level) + " "
          : "";  // first/no-change: <Lv.n> tag carries the level
  addLine(msg, titleLine("[[RIVER FLOOD]]", opt.now_epoch), 6);
  addLine(msg, "[WX] " + tag + " " + location + " (" + level_prefix +
                   "Flood since " + r.issued_time + ")",
          6);  // line 5256; [WX] normal priority 2
  addLine(msg, "[WX] Flood Info URL https://www.jma.go.jp/bosai/flood/", 6);
  finish(msg, opt);
  return msg;
}

NetMessage NetRenderer::renderRiverLifted(const RiverLifted& r,
                                          const RenderOptions& opt) const {
  NetMessage msg;
  msg.dc = 11;
  msg.cross = r.cross;
  msg.is_update = true;
  if (r.old_level < 3) return msg;  // line 5303: not sent
  std::string overall_tag = r.new_level == 1 ? "LIFTED"
                            : r.new_level == 2 ? "LIFTED D/G"
                            : "D/G Lv." + std::to_string(r.new_level);
  std::string level_prefix =
      (r.old_level > 0 && r.old_level != r.new_level)
          ? "L:" + std::to_string(r.old_level) + "->" +
                std::to_string(r.new_level) + " "
          : "";
  std::string desc = level_prefix + "Flood";
  if (!r.issued_time.empty()) desc += " since " + r.issued_time;
  addLine(msg, titleLine("[[RIVER FLOOD]]", opt.now_epoch), 6);
  addLine(msg, "[WX] <" + overall_tag + "> " +
                   riverLocation(dict_, r.river_name_jp, r.pref_jp) + " (" +
                   desc + ")",
          6);  // line 5321
  finish(msg, opt);
  return msg;
}


// ---- content/subject keys ----------------------------------------------
// Exact dcr::contentKey/subjectKey string forms (dcr_link.hpp).
// The network payloads carry names/floats, not the coded fields
// (epicenter code, magnitude code, region codes, ...), so without
// KeyHints from a code-table join these return empty: the arbiter
// then never suppresses, which is the documented limitation.

namespace {
bool hasOrigin(const KeyHints& h) {
  return h.utc_day && h.utc_hour && h.utc_minute;
}
bool hasAnnounce(const KeyHints& h) {
  return h.utc_month && h.utc_day && h.utc_hour && h.utc_minute;
}
std::string originStr(const KeyHints& h) {
  return std::to_string(*h.utc_day) + "/" + std::to_string(*h.utc_hour) +
         ":" + std::to_string(*h.utc_minute);
}
std::string announceStr(const KeyHints& h) {
  return std::to_string(*h.utc_month) + "/" + std::to_string(*h.utc_day) +
         " " + std::to_string(*h.utc_hour) + ":" +
         std::to_string(*h.utc_minute);
}
KeyResult missing(const char* why) {
  KeyResult r;
  r.missing = why;
  return r;
}
}  // namespace

KeyResult eewKeys(const EewEvent&, const KeyHints& h) {
  if (!hasOrigin(h))
    return missing("origin time UTC (P2PQuake EEW carries no origin "
                   "time; Wolfx OriginTime is JST display only)");
  if (!h.epicenter_code)
    return missing("epicenter code (payload carries hypocenter name)");
  if (!h.magnitude_code)
    return missing("magnitude code (payload carries magnitude float)");
  if (!h.intensity_upper)
    return missing("intensity upper code (payload carries scale)");
  KeyResult r;
  r.content_key = "dc1|" + originStr(h) +
                  "|ep" + std::to_string(*h.epicenter_code) +
                  "|ma" + std::to_string(*h.magnitude_code) +
                  "|ul" + std::to_string(*h.intensity_upper);
  r.subject_key = "dc1|" + originStr(h) +
                  "|ep" + std::to_string(*h.epicenter_code);
  return r;
}

KeyResult eqKeys(const KeyHints& h, bool intensity_form) {
  if (!hasOrigin(h)) return missing("origin time UTC");
  KeyResult r;
  if (intensity_form) {  // Dc3
    if (!h.intensity_code) return missing("Dc3 intensity code");
    if (!h.prefecture_code) return missing("Dc3 prefecture code");
    r.content_key = "dc3|" + originStr(h) +
                    "|es" + std::to_string(*h.intensity_code) +
                    "|pl" + std::to_string(*h.prefecture_code);
    if (!h.epicenter_code) return missing("epicenter code");
    r.subject_key = "dc3|" + originStr(h) + "|ep" +
                    std::to_string(*h.epicenter_code);
    return r;
  }
  if (!h.epicenter_code)
    return missing("epicenter code (payload carries hypocenter name)");
  if (!h.magnitude_code)
    return missing("magnitude code (payload carries magnitude float)");
  r.content_key = "dc2|" + originStr(h) +
                  "|ep" + std::to_string(*h.epicenter_code) +
                  "|ma" + std::to_string(*h.magnitude_code);
  r.subject_key = "dc2|" + originStr(h) +
                  "|ep" + std::to_string(*h.epicenter_code);
  return r;
}

KeyResult tsunamiKeys(const KeyHints& h, bool potential_form) {
  if (!hasAnnounce(h)) return missing("announcement time UTC");
  if (h.sites.empty())
    return missing("tsunami region codes (payload carries area names)");
  KeyResult r;
  if (potential_form) {  // Dc6
    if (!h.potential_code) return missing("Dc6 potential code");
    r.content_key = "dc6|" + announceStr(h) +
                    "|tp" + std::to_string(*h.potential_code);
    r.subject_key = "dc6";
  } else {  // Dc5
    if (!h.warning_code) return missing("Dc5 warning code");
    r.content_key = "dc5|" + announceStr(h) +
                    "|dw" + std::to_string(*h.warning_code);
    r.subject_key = "dc5";
  }
  for (auto& s : h.sites)
    r.content_key += "|pl" + std::to_string(s.second);
  return r;
}

KeyResult weatherKeys(const KeyHints& h) {
  if (!hasAnnounce(h)) return missing("announcement time UTC");
  if (!h.area_class)
    return missing("Dc10 area class (network area code is class10)");
  if (h.sites.empty())
    return missing("Dc10 region codes (network kinds are VPWW codes)");
  KeyResult r;
  r.content_key = "dc10|" + announceStr(h) +
                  "|ar" + std::to_string(*h.area_class);
  r.subject_key = "dc10|ar" + std::to_string(*h.area_class);
  for (auto& s : h.sites) {
    r.content_key += "|ww" + std::to_string(s.first) + ":" +
                     std::to_string(s.second);
    r.subject_key += "|pl" + std::to_string(s.second);
  }
  return r;
}

KeyResult volcanoKeys(const KeyHints& h, bool ash_form) {
  if (!h.volcano_code)
    return missing("volcano code (payload carries volcano name; the "
                   "dictionary code is unverified against MT43 vo)");
  if (!hasOrigin(h)) return missing("event date-time UTC");
  if (!h.warning_code) return missing("volcano warning code");
  int dc = ash_form ? 9 : 8;
  KeyResult r;
  r.content_key = "dc" + std::to_string(dc) +
                  "|vo" + std::to_string(*h.volcano_code) + "|" +
                  originStr(h) + "|dw" + std::to_string(*h.warning_code);
  r.subject_key =
      "dc" + std::to_string(dc) + "|vo" + std::to_string(*h.volcano_code);
  return r;
}

KeyResult riverKeys(const KeyHints& h) {
  if (!hasAnnounce(h)) return missing("announcement time UTC");
  if (h.sites.empty())
    return missing("Dc11 river/region codes (payload carries river name)");
  KeyResult r;
  r.content_key = "dc11|" + announceStr(h);
  r.subject_key = "dc11";
  for (auto& s : h.sites) {
    r.content_key += "|lv" + std::to_string(s.first) + ":" +
                     std::to_string(s.second);
    r.subject_key += "|pl" + std::to_string(s.second);
  }
  return r;
}

KeyResult typhoonKeys(const KeyHints& h) {
  if (!h.typhoon_number_code)
    return missing("Dc12 typhoon number code (payload number is the "
                   "JMA sequential number, unverified against tn)");
  if (!h.typhoon_dt_code) return missing("Dc12 dt code");
  if (!h.typhoon_du_code) return missing("Dc12 du code");
  if (!hasOrigin(h)) return missing("base time UTC");
  KeyResult r;
  r.content_key = "dc12|tn" + std::to_string(*h.typhoon_number_code) +
                  "|dt" + std::to_string(*h.typhoon_dt_code) + "|du" +
                  std::to_string(*h.typhoon_du_code) + "|" + originStr(h);
  r.subject_key = "dc12|tn" + std::to_string(*h.typhoon_number_code);
  return r;
}

}  // namespace jpeq_lite

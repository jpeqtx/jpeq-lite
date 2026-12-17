// net_render.h -- network-side English rendering for JPEQ Lite.
//
// Turns the net/ parsed structures (EEW, weather state, and the
// net_parse.h parsers for earthquake 551/VXSE51-53, tsunami
// 552/VTSE41, volcano VFVO50, typhoon VPTW60-65, river VXKO)
// into the exact English
// message forms of current Python JPEQ
// (logic-completeness-2026-12-13/jpeq_tx_yakitama_40.py; line numbers
// cited in net_render.cpp).  English comes only from the jpeq
// dictionary (core/data/jpeq_dict.bin, 5,481 entries) and the fixed
// templates/tables in net_render.cpp -- no runtime AI/machine
// translation, no invented forms.
//
// Unknown names/codes render as visible fixed markers
// ("(untranslated)", "UNK WARNING (code:xx)"), never as Japanese
// passthrough and never silently dropped.  The final Japanese guard
// downstream (core guard_english_text) still applies.
//
// Test messages: every render entry point takes is_test in its
// options; when set, every line is prefixed "[[TEST]] " and
// NetMessage::is_test is true so split_for_transport() marks every
// transport chunk.
//
// Portable C++17, no Arduino dependency.  EEW rendering is
// allocation-light: one dictionary binary search for the hypocenter
// name plus fixed-size formatting into a single reserved string.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#if __has_include("jpeq_lite/dictionary.hpp")
#include "jpeq_lite/dictionary.hpp"
#else
#include "dictionary.hpp"  // vendor layout (sync_modules.sh)
#endif
#if __has_include("jpeq_lite/eew.h")
#include "eew.h"
#else
#include "eew.h"
#endif
#if __has_include("jpeq_lite/weather_state.h")
#include "weather_state.h"
#else
#include "weather_state.h"
#endif
#if __has_include("jpeq_lite/cross_key.h")
#include "jpeq_lite/cross_key.h"
#else
#include "cross_key.h"
#endif

namespace jpeq_lite {

// One rendered report: lines with their Python queue priorities
// (inputs-spec-v0.1.md section 9), ready for
// Pipeline::offer_network_message().
struct NetMessage {
  struct Line {
    std::string text;
    int priority = 7;  // rank 7 other
  };
  std::vector<Line> lines;
  bool is_test = false;
  int dc = 0;  // MT43 category this report corresponds to (0 = none)
  // Cross-source first-arrival keys in dcr::contentKey/subjectKey
  // form.  Empty when the network payload cannot supply the fields
  // the satellite key is built from (see KeyHints below); an empty
  // key never suppresses in the arbiter.  Never guessed.
  std::string content_key;
  std::string subject_key;
  bool is_update = false;  // upgrade/downgrade/correction/cancel
  // Canonical cross-path identity (cross_key.h): subject + facets
  // both paths can compute.  This is what the pipeline arbitrates
  // on; content_key/subject_key above remain the satellite-form
  // keys for callers that supply KeyHints.
  CrossIdentity cross;
  // Source tag appended to the first line at queue time as
  // " [TAG]" (YNGMT 2026-12-14): satellite=DCR, JMA network=JMA,
  // P2PQuake=P2P, Wolfx=WFX. Empty = no tag.
  std::string source_tag = "JMA";
};

// Satellite-key fields the network payloads do not carry.  A caller
// that obtained them from a structured source (e.g. a JMA XML code
// table join) may supply them; the key builders then produce the
// exact dcr::contentKey/subjectKey strings.  Without every required
// field the builders return empty keys and say why in `missing`.
struct KeyHints {
  std::optional<int> epicenter_code;      // Dc1/Dc2/Dc3 ep
  std::optional<int> magnitude_code;      // Dc1/Dc2 ma
  std::optional<int> intensity_upper;     // Dc1 ul
  std::optional<int> intensity_code;      // Dc3 es (best site)
  std::optional<int64_t> prefecture_code; // Dc3 pl (best site)
  std::optional<int> warning_code;        // Dc5 dw / Dc8 dw / Dc9 dw1
  std::optional<int> potential_code;      // Dc6 tp
  std::optional<int> volcano_code;        // Dc8/Dc9 vo
  std::optional<int> area_class;          // Dc10 ar
  std::optional<int> typhoon_number_code; // Dc12 tn
  std::optional<int> typhoon_dt_code;     // Dc12 dt
  std::optional<int> typhoon_du_code;     // Dc12 du (elapsed hours)
  // Dc5/Dc6/Dc10/Dc11/Dc14 site lists, in satellite order:
  // (small field, target code); Dc11 lv:pl, Dc10 ww:pl, Dc14 dw:pl,
  // Dc5/Dc6 pl only (small field ignored).
  std::vector<std::pair<int, int64_t>> sites;
  // Announcement/event time in UTC as (month, day, hour, minute);
  // Dc1/Dc2/Dc3 use origin time (day, hour, minute), Dc8/Dc9 event
  // date-time, Dc12 base time, the rest announcement time.
  std::optional<int> utc_month, utc_day, utc_hour, utc_minute;
};

struct KeyResult {
  std::string content_key;
  std::string subject_key;
  const char* missing = "";  // why empty, when empty
};

// Key builders, one per network category.  Each returns empty keys
// (with `missing` naming the absent field) unless KeyHints supplies
// everything the satellite form needs.  The network payloads as
// parsed today carry none of the coded fields (names and floats
// only), so in practice these return empty until a code-table join
// exists -- documented limitation, never a guess.
KeyResult eewKeys(const EewEvent& ev, const KeyHints& hints);
KeyResult eqKeys(const KeyHints& hints, bool intensity_form);
KeyResult tsunamiKeys(const KeyHints& hints, bool potential_form);
KeyResult weatherKeys(const KeyHints& hints);
KeyResult volcanoKeys(const KeyHints& hints, bool ash_form);
KeyResult riverKeys(const KeyHints& hints);
KeyResult typhoonKeys(const KeyHints& hints);

// ---- renderer-input structures for categories without parsers yet --
// Field sets mirror exactly what the Python handlers read; a future
// parser fills these and rendering does not change.

struct EqPoint {
  std::string pref_jp;
  std::string addr_jp;
  int scale = 0;  // internal scale (10=1 ... 70=7)
};

struct EqReport {  // P2PQuake 551 / Wolfx jma_eq (handle_eq, line 2167)
  std::string event_id;
  std::string time_display;  // "YYYY/MM/DD HH:MM[:SS]" as received
  std::string hypocenter_name_jp;
  std::optional<double> magnitude;
  bool magnitude_over10 = false;
  std::optional<double> depth_km;
  bool depth_very_shallow = false;
  bool depth_over500 = false;
  std::optional<double> latitude, longitude;
  int max_scale = 0;
  std::vector<EqPoint> points;
  std::string domestic_tsunami;  // "None" => NO TSUNAMI THREAT (FINAL)
  bool no_tsunami_threat = false;
  bool cancelled = false;
  bool correction = false;
  bool preliminary = false;  // 554 / ScalePrompt form
  std::string issue_type;    // 551 issue.type (ScalePrompt/Destination/
                             // ScaleAndDestination/DetailScale/Foreign)
  std::string issue_correct; // 551 issue.correct (None/Unknown/...)
  CrossIdentity cross;  // filled by the parser (net_parse.h)
};

struct TsunamiArea {  // P2PQuake 552 areas[] (handle_tsunami, line 1552)
  std::string name_jp;
  std::string grade;  // MajorWarning / Warning / Advisory / Watch
  std::string height;   // "", "巨大", "高い", "3", "0.5", ... as received
  std::string arrival;  // "", "到達済み", "HH:MM", ... as received
  bool immediate = false;
};

struct TsunamiReport {
  bool cancelled = false;
  std::vector<TsunamiArea> areas;
  // Previous active grades (name_jp -> grade) in insertion order;
  // empty means first issue.  Drives U/G, D/G and LIFTED lines.
  std::vector<std::pair<std::string, std::string>> prev_grades;
  std::string now_display;  // "YYYY/MM/DD HH:MM" JST
  std::string hypocenter_name_jp;
  std::optional<double> magnitude;
  CrossIdentity cross;
  // Source tag appended to the first line at queue time as
  // " [TAG]" (YNGMT 2026-12-14): satellite=DCR, JMA network=JMA,
  // P2PQuake=P2P, Wolfx=WFX. Empty = no tag.
  std::string source_tag = "JMA";
};

struct VolcanoReport {  // VFVO50 (_send_volcano_messages, line 4762)
  std::string volcano_name_jp;
  int level = 1;
  int old_level = 0;  // 0 = first / unknown
  enum class Condition { kNew, kRaise, kLower, kContinue, kSwitch, kOther };
  Condition condition = Condition::kNew;
  std::string warning_type_jp;      // e.g. 噴火警報(火口周辺)
  std::string old_warning_type_jp;  // switch only
  std::string issued_time;          // "HH:MM"
  std::string now_display;          // "YYYY/MM/DD HH:MM" JST
  CrossIdentity cross;
  // Source tag appended to the first line at queue time as
  // " [TAG]" (YNGMT 2026-12-14): satellite=DCR, JMA network=JMA,
  // P2PQuake=P2P, Wolfx=WFX. Empty = no tag.
  std::string source_tag = "JMA";
};

struct VolcanoLifted {  // _send_volcano_lifted_messages_if_ready, 4843
  std::string volcano_name_jp;
  struct Item {
    int old_level = 0;
    int new_level = 1;
    std::string issued_time;  // "HH:MM", may be empty
  };
  std::vector<Item> items;
  CrossIdentity cross;
  // Source tag appended to the first line at queue time as
  // " [TAG]" (YNGMT 2026-12-14): satellite=DCR, JMA network=JMA,
  // P2PQuake=P2P, Wolfx=WFX. Empty = no tag.
  std::string source_tag = "JMA";
};

struct TyphoonReport {  // VPTW60-65 (_fetch_typhoon_info, line 5385)
  std::string number;          // e.g. "7" ("" if unknown)
  std::string name;            // as received; Japanese -> marker
  std::string pressure_hpa;    // "" if unknown
  std::string max_wind_ms;
  std::string gust_ms;
  // (direction_jp or "全域"/"All", radius_km)
  std::vector<std::pair<std::string, int>> storm_axes;
  std::vector<std::pair<std::string, int>> gale_axes;
  std::optional<double> latitude, longitude;
  std::string direction_jp;  // movement direction
  std::string speed_kmh;
  std::string update_display;  // "YYYY/MM/DD HH:MM" JST, may be empty
  enum class Transition {
    kNone, kNewBirth, kRebirth, kExtratropical, kTropicalDepression,
    kDissipated
  };
  Transition transition = Transition::kNone;
  std::string transition_since;  // birth display for NEW/REBIRTH
  CrossIdentity cross;
  // Source tag appended to the first line at queue time as
  // " [TAG]" (YNGMT 2026-12-14): satellite=DCR, JMA network=JMA,
  // P2PQuake=P2P, Wolfx=WFX. Empty = no tag.
  std::string source_tag = "JMA";
};

struct RiverReport {  // VXKO (_send_river_flood_messages, line 5216)
  std::string river_name_jp;  // dictionary key form if known
  std::string pref_jp;        // disambiguates same-name rivers
  int level = 3;
  int old_level = 0;  // 0 = first / unknown
  std::string issued_time;  // "HH:MM"
  CrossIdentity cross;
  // Source tag appended to the first line at queue time as
  // " [TAG]" (YNGMT 2026-12-14): satellite=DCR, JMA network=JMA,
  // P2PQuake=P2P, Wolfx=WFX. Empty = no tag.
  std::string source_tag = "JMA";
};

struct RiverLifted {  // _send_river_flood_lifted_messages_if_ready, 5262
  std::string river_name_jp;
  std::string pref_jp;
  int old_level = 0;
  int new_level = 1;
  std::string issued_time;  // "HH:MM", may be empty
  CrossIdentity cross;
  // Source tag appended to the first line at queue time as
  // " [TAG]" (YNGMT 2026-12-14): satellite=DCR, JMA network=JMA,
  // P2PQuake=P2P, Wolfx=WFX. Empty = no tag.
  std::string source_tag = "JMA";
};

struct WeatherLiftedArea {  // _send_lifted_messages_if_ready, line 4301
  uint32_t area_code = 0;
  std::vector<LiftedKind> items;
  int current_max_level = 0;  // URL line only when >= 3 (Python)
};

struct RenderOptions {
  bool is_test = false;
  // Title-line date for standalone change/lifted reports
  // (2026-12-17 title-line rule).  0 = title without date.
  int64_t now_epoch = 0;
  // EEW/EQ/typhoon map URL lines (Python defaults: EEW first send
  // only, EQ on, typhoon on).  The caller decides "first".
  bool include_map_url = false;
  KeyHints key_hints;
};

class NetRenderer {
 public:
  // jpeq_dict may be nullptr (degraded: fixed forms only, every
  // dictionary name renders as the visible marker).
  explicit NetRenderer(const Dictionary* jpeq_dict) : dict_(jpeq_dict) {}

  // EEW (handle_eew, line 1853).  previous_summary is the detail
  // form quoted by a cancellation ("<epi> | M:.. | I:.. | ..."),
  // as produced by eewDetailSummary() for the prior report of the
  // same event; empty renders "[EEW] <CANCELLED>" alone (v4.0).
  NetMessage renderEew(const EewEvent& ev, const RenderOptions& opt,
                       const std::string& previous_summary = "") const;
  std::string eewDetailSummary(const EewEvent& ev) const;

  NetMessage renderEq(const EqReport& eq, const RenderOptions& opt) const;
  NetMessage renderTsunami(const TsunamiReport& ts,
                           const RenderOptions& opt) const;

  // Weather warning changes from WeatherStateTable::collectSendable
  // (_send_weather_messages, line 4118).  now_epoch is JST-rendered
  // for the header; kind issue times come from KindState epochs.
  NetMessage renderWeatherChanges(
      const std::vector<AreaSendChange>& changes, int64_t now_epoch,
      const RenderOptions& opt) const;
  NetMessage renderWeatherLifted(
      const std::vector<WeatherLiftedArea>& areas,
      const RenderOptions& opt) const;

  NetMessage renderVolcano(const VolcanoReport& v,
                           const RenderOptions& opt) const;
  NetMessage renderVolcanoLifted(const VolcanoLifted& v,
                                 const RenderOptions& opt) const;
  // Header + transition + summary + map URL for a batch
  // (_send_typhoon_info_if_needed, line 5717).
  NetMessage renderTyphoons(const std::vector<TyphoonReport>& tys,
                            const std::string& now_display,
                            const RenderOptions& opt) const;
  NetMessage renderRiver(const RiverReport& r,
                         const RenderOptions& opt) const;
  NetMessage renderRiverLifted(const RiverLifted& r,
                               const RenderOptions& opt) const;

  // Name resolution, exposed for tests (Python epicenter_en 955,
  // pref_en 921, town_to_romaji 1001, _area_en 1500).
  std::string epicenterEn(const std::string& name_jp) const;
  std::string prefEn(const std::string& pref_jp) const;
  std::string townEn(const std::string& town_jp,
                     const std::string& pref_jp) const;
  std::string seaAreaEn(const std::string& name_jp) const;
  // DM query name resolution (same dictionary paths as rendering;
  // unknown -> "(untranslated)" marker, never Japanese).
  std::string volcanoEn(const std::string& name_jp) const;
  std::string riverEn(const std::string& name_jp,
                      const std::string& pref_jp) const;

 private:
  std::optional<std::string> dictEn(const char* section,
                                    const std::string& key) const;
  std::string epicenterEnDepth(const std::string& name_jp, int depth) const;
  const Dictionary* dict_;
};

// Fixed tables, exposed for tests.
const char* warningKindEn(int kind_code);  // nullptr = unknown code
int warningKindSortPriority(int kind_code);
bool weatherAreaEn(uint32_t area_code, const char** en, uint32_t* url_code);
// All 142 monitored areas (MONITORED_AREAS); url_code is also the
// R8 office code for every area (verified against Python
// _build_r8_class10_office_map, 58 offices).
struct WeatherAreaInfo {
  uint32_t code;
  const char* en;
  uint32_t url_code;
};
const WeatherAreaInfo* weatherAreas(std::size_t& count);
const char* volcanoLevelLabel(int level);
const char* riverLevelLabel(int level);  // "" when none (Python dict .get)
std::string formatJst(int64_t epoch_sec, bool with_date);

}  // namespace jpeq_lite

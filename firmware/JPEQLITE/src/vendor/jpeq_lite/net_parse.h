// net_parse.h -- network telegram parsers + state retention for
// JPEQ Lite: the input side that fills the net_render.h report
// structures and their canonical cross-path identities
// (cross_key.h).
//
// Sources, confirmed from jpeq_tx_yakitama_40.py (line numbers in
// net_parse.cpp):
//   earthquake  P2PQuake 551 (554 preliminary), Wolfx jma_eqlist,
//               JMA XML VXSE51/52/53 (51 intensity flash, 52
//               hypocenter flash, 53 hypocenter+intensity; the
//               parser accepts the family and extracts what each
//               telegram carries)
//   tsunami     P2PQuake 552, JMA XML VTSE41
//   volcano     JMA XML VFVO50
//   typhoon     JMA XML VPTW60-65
//   river       JMA XML VXKOii
//   feed        Atom entry scan (id / link href / updated) for the
//               JMA XML feeds, so the caller fetches only the
//               telegrams it handles
//
// Parsing is bounded and single-pass, suitable for ESP32S3:
//   * JSON (551/552/jma_eq): a field extractor over the frame the
//     caller already holds; no DOM.  Caps: input 256 KB, nesting
//     depth 16, points kept 512, tsunami areas 128, strings 1 KB.
//     Extra points/areas beyond the cap are counted, not stored.
//   * XML: an incremental SAX scanner (XmlSax) fed in chunks; it
//     buffers at most one tag (4 KB cap) plus the element stack
//     (depth 32).  Captured text per element is capped at 1 KB.
//     Total input cap 1 MB per telegram.  No DOM is built.
//   * Trackers retain bounded state (see each class).
// Malformed or over-cap input fails the whole parse and leaves
// tracker state unchanged; nothing is guessed.
//
// State trackers mirror the Python handlers' previous-grade /
// previous-level retention so upgrade, downgrade (including back
// to a previous level) and cancellation are detected on the
// network side too, and produce the render report + identity.
// A tracker returns nullopt when the telegram is a repeat of the
// current state (nothing to send), exactly where Python's
// snapshot/hash checks suppress re-sends.
//
// Portable C++17, no Arduino dependency.
#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if __has_include("jpeq_lite/net_render.h")
#include "jpeq_lite/net_render.h"
#else
#include "net_render.h"  // vendor layout (sync_modules.sh)
#endif

namespace jpeq_lite {

// ---- bounded incremental XML SAX scanner ------------------------------
// Events carry the local name (namespace prefix stripped) and, for
// start elements, the attributes the JMA telegram parsers below
// read (type / codeType / unit / condition / href, as in Python).
// Text is delivered in pieces; entity references (&amp; etc. and
// numeric) are decoded, CDATA is passed through as text.
class XmlSax {
 public:
  struct Attrs {
    std::string type;
    std::string code_type;
    std::string unit;
    std::string condition;
    std::string href;
  };
  struct Handler {
    std::function<void(const std::string& local_name, const Attrs& attrs)>
        on_start;
    std::function<void(const std::string& local_name)> on_end;
    std::function<void(std::string_view text)> on_text;
  };
  static constexpr std::size_t kMaxInputBytes = 1024 * 1024;
  static constexpr std::size_t kMaxTagBytes = 4096;
  static constexpr std::size_t kMaxDepth = 32;

  explicit XmlSax(Handler handler,
                  std::size_t max_input_bytes = kMaxInputBytes)
      : handler_(std::move(handler)), max_input_bytes_(max_input_bytes) {}
  // Feed one chunk; returns false on malformed/over-cap input.
  bool feed(std::string_view chunk);
  // Finish: false when a tag or element is left open.
  bool finish();
  bool ok() const { return ok_; }

 private:
  // Consumes from buf (advanced past processed input); the caller
  // retains any incomplete tail.  Processing runs directly over
  // the caller's buffer: copying a 159 KiB Atom feed into an
  // internal-RAM std::string (and front-erasing it per tag, the
  // original implementation) exhausted/fragmented the heap and
  // tripped the task watchdog on device (2026-12-13).
  bool process(std::string_view& buf, bool final);
  Handler handler_;
  std::string pending_;  // incomplete markup/text tail only
  std::vector<std::string> stack_;
  std::size_t total_bytes_ = 0;
  std::size_t max_input_bytes_ = kMaxInputBytes;
  bool ok_ = true;
};

// ---- Atom feed entries -------------------------------------------------
struct AtomEntry {
  std::string id;
  std::string href;
  std::string updated;  // ISO8601 as received
};
// Scan a JMA Atom feed; at most `cap` entries are kept (the rest
// are counted in *dropped when non-null).  Entries are returned in
// feed order; callers sort by `updated` as Python does.
std::optional<std::vector<AtomEntry>> scanAtomEntries(
    std::string_view xml, std::size_t cap, std::size_t* dropped = nullptr);
// Filtered form: keep only entries whose href contains one of the
// substrings (extra_l.xml is 2.7 MiB / 4551 entries; the weather
// and typhoon checks need only their telegram codes).
std::optional<std::vector<AtomEntry>> scanAtomEntriesFiltered(
    std::string_view xml, std::size_t cap,
    const std::vector<std::string>& href_substrings,
    std::size_t* dropped = nullptr,
    bool latest_per_code_region = false);
// latest_per_code_region: keep only the newest entry per
// (matched substring, trailing _NNNNNN region in href).  The
// weather XML state keeps one snapshot per (code, region)
// anyway; retaining all ~2,500 VPWW entries of extra_l.xml in
// internal RAM exhausted the heap on device (2026-12-14:
// free heap 7.8 KiB, R8 sweep 58/58 failed).

// Processed telegram-id ring (hashes only): the feed dedup Python
// keeps as processed id sets (cap 5000 there; 512 hashes here).
class ProcessedIds {
 public:
  explicit ProcessedIds(std::size_t cap = 512) : cap_(cap) {}
  // true when newly recorded, false when already present.
  bool record(const std::string& id);
  bool contains(const std::string& id) const;
  std::size_t size() const { return ring_.size(); }

 private:
  std::size_t cap_;
  std::vector<uint64_t> ring_;
  std::size_t next_ = 0;
};

// ---- earthquake ---------------------------------------------------------
struct ParsedEq {
  EqReport report;
  int code = 0;  // 551 / 554 / 0 (XML, Wolfx)
  std::size_t points_dropped = 0;
  bool is_test = false;  // training/test telegram: never broadcast
};
// P2PQuake 551/554 frame (handle_eq fields + earthquake.time).
std::optional<ParsedEq> parseP2pQuakeEq(const std::string& json);
// Wolfx jma_eqlist.json payload (No1..No50, newest first).
// Entries have no observation points; fallback reports only.
// event_id is "wolfx-<EventID>" (JMA ID space, not P2PQuake).
std::vector<ParsedEq> parseWolfxEqList(const std::string& json);
// JMA XML VXSE51/52/53 telegram.  `telegram` receives the family
// member when the caller knows it from the feed entry id (the XML
// body itself does not carry the VXSE code); parsing does not
// depend on it.
std::optional<ParsedEq> parseVxseEq(std::string_view xml);

// ---- tsunami -------------------------------------------------------------
struct ParsedTsunami {
  bool cancelled = false;
  std::vector<TsunamiArea> areas;
  // Region codes parallel to areas, when the source carries them
  // (VTSE41 Area Code) or the name joins the code table; 0 = none.
  std::vector<int> area_codes;
  std::string event_id;
  std::string hypocenter_name_jp;
  std::optional<double> magnitude;
  std::string issue_display;  // JST "YYYY/MM/DD HH:MM" when known
  bool is_test = false;       // Control Status != 通常 (VTSE41)
};
// VTSE51 (津波情報) / VTSE52 (沖合の津波観測に関する情報):
// observed heights per station/area.
struct TsunamiObservation {
  std::string name_jp;   // station or area name as received
  std::string height;    // MaxHeight TsunamiHeight text, "" if none
  std::string arrival;   // FirstHeight ArrivalTime HH:MM / condition
  bool is_test = false;
};
std::optional<std::vector<TsunamiObservation>> parseVtsegObservation(
    std::string_view xml);
// P2PQuake 552 frame (handle_tsunami fields).
std::optional<ParsedTsunami> parseP2pQuakeTsunami(const std::string& json);
// JMA XML VTSE41 telegram (Kind Name grade, Area Name/Code,
// Status; 解除 items are lifted areas).
std::optional<ParsedTsunami> parseVtsegTsunami(std::string_view xml);

// Previous-grade retention + transition detection (handle_tsunami).
// Cancellation timing mirrors Python: suppressed within 90 s of
// issue, blocked while JMA still shows warnings active, and within
// 300 s when the JMA check is unknown.  The caller supplies the
// JMA cross-check result (true = still active, false = none,
// nullopt = unknown); the tracker never fetches anything itself.
class TsunamiTracker {
 public:
  struct Outcome {
    TsunamiReport report;
    bool send = true;
  };
  // Returns nullopt when nothing should be sent (repeat of the
  // current grade map, or a suppressed cancellation).
  std::optional<Outcome> apply(const ParsedTsunami& parsed,
                               int64_t now_epoch,
                               std::optional<bool> jma_still_active);
  bool active() const { return !grades_.empty(); }
  // DM query snapshot: (area name JP, grade, region code) list.
  const std::vector<std::pair<std::string, std::pair<std::string, int>>>&
  grades() const { return grades_; }
  // Satellite-side grade change observed by the caller: keeps the
  // previous-grade state truthful so a later network downgrade
  // back to an earlier grade map is presented (and the cross
  // arbiter decides emission), instead of looking like a repeat.
  void noteExternal(const std::string& area_name_jp,
                    const std::string& grade, int region_code = 0);
  void noteExternalCancel();
  // Seed the active grade map without sending (startup history).
  void seed(const ParsedTsunami& parsed, int64_t now_epoch);
  const std::string& last_event_id() const { return last_event_id_; }
  int64_t issue_epoch() const { return issue_epoch_; }

 private:
  // area name -> (grade, region code), insertion order kept.
  std::vector<std::pair<std::string, std::pair<std::string, int>>> grades_;
  std::string last_event_id_;
  std::string last_fingerprint_;
  int64_t issue_epoch_ = 0;
};

// ---- volcano -------------------------------------------------------------
struct ParsedVolcano {
  std::string volcano_name_jp;
  std::optional<int> volcano_code;  // XML Area Code / name table
  int kind_code = 0;                // Kind Code (11-15, 41-47, ...)
  int last_kind_code = 0;           // LastKind Code, 0 = none
  int level = 0;                    // from kind code, 0 = unknown
  int last_level = 0;
  std::string condition;            // 引上げ/引下げ/継続/切替/解除/...
  std::string warning_type_jp;      // from Head Title
  std::string info_type;            // 発表/訂正/取消/...
  std::string event_id;
  std::string report_display;       // JST "YYYY/MM/DD HH:MM"
  std::string report_time;          // JST "HH:MM"
  bool is_test = false;             // Control Status != 通常
};
std::optional<ParsedVolcano> parseVfvo50(std::string_view xml);
// In-force volcano warnings from the JMA bosai JSON list
// (https://www.jma.go.jp/bosai/volcano/data/warning.json), for
// startup seeding: VFVO50 telegrams only carry recent changes, so
// a volcano at Level 2 since months ago (Aso, 2026-09-01) never
// appears in eqvol.xml.  Python has no such seeding (its #VOL
// misses long-standing warnings); Lite seeds from this list and
// the difference is recorded in PARITY-GAPS.  Only entries whose
// kind code maps to a level >= 2 are returned; island-volcano
// codes without a level in the Python table (22, 36) are skipped,
// never guessed.
std::vector<ParsedVolcano> parseVolcanoWarningJson(
    std::string_view json);

// Previous-level retention (_handle_volcano_info + snapshot send
// checks).  Level >= 2 reports and lifts/downgrades from >= 2 are
// sendable; a repeat of the current snapshot is not.
class VolcanoTracker {
 public:
  struct Outcome {
    // A downgrade to level >= 2 produces both, as Python sends the
    // state report and the downgrade notice.
    std::optional<VolcanoReport> report;
    std::optional<VolcanoLifted> lifted;
  };
  std::optional<Outcome> apply(const ParsedVolcano& parsed,
                               int64_t now_epoch);
  void seed(const ParsedVolcano& parsed, int64_t now_epoch);
  // Satellite-side level change (see TsunamiTracker::noteExternal).
  void noteExternal(const std::string& volcano_name_jp, int level,
                    int64_t now_epoch);
  std::size_t tracked() const { return state_.size(); }
  struct Snapshot {
    std::string volcano_name_jp;
    int level = 1;
    std::string condition;
    std::string warning_type_jp;
    std::string issued_time;
    int64_t updated_epoch = 0;
    // What was actually broadcast (persisted as-is; the current
    // state must never be saved as if already sent).
    bool sent_valid = false;
    int sent_level = 0;
    std::string sent_condition;
    std::string sent_warning_type;
  };
  std::vector<Snapshot> snapshots() const {
    std::vector<Snapshot> out;
    for (const auto& st : state_)
      out.push_back({st.key, st.level, st.condition,
                     st.warning_type_jp, st.issued_time,
                     st.updated_epoch, st.sent_snapshot_valid,
                     st.sent_level, st.sent_condition,
                     st.sent_warning_type});
    return out;
  }
  // Restore the broadcast snapshot after seed() at startup, so a
  // change that arrived while the unit was down (current != sent)
  // is still broadcast instead of being marked sent.
  void restoreSent(const std::string& name_jp, bool valid, int level,
                   const std::string& condition,
                   const std::string& warning_type) {
    for (auto& st : state_)
      if (st.key == name_jp) {
        st.sent_snapshot_valid = valid;
        st.sent_level = level;
        st.sent_condition = condition;
        st.sent_warning_type = warning_type;
      }
  }

 private:
  struct State {
    std::string key;  // volcano name (Python state key)
    int level = 1;
    std::string condition;
    std::string warning_type_jp;
    std::string issued_time;
    int64_t updated_epoch = 0;
    bool sent_snapshot_valid = false;
    int sent_level = 0;
    std::string sent_condition;
    std::string sent_warning_type;
  };
  std::vector<State> state_;
};

// ---- river ---------------------------------------------------------------
struct ParsedRiver {
  std::string river_name_jp;
  std::string river_code;  // Area Code as received (digits)
  int kind_code = 0;
  int level = 0;  // JPEQ level 2-5 from the kind code table
  bool lifted_code = false;     // code 10 / InfoType 取消
  bool downgrade_code = false;  // code 22 (警報解除 -> level 2)
  std::vector<std::string> pref_names_jp;
  std::string info_type;
  std::string event_id;
  std::string report_display;
  std::string report_time;
  bool is_test = false;
};
std::optional<ParsedRiver> parseVxko(std::string_view xml);

// Previous-level retention (_handle_river_flood_info + snapshot
// checks).  The first pass after startup is state reconstruction
// only (Python): call seed() for those telegrams, apply() after.
class RiverTracker {
 public:
  struct Outcome {
    std::optional<RiverReport> report;
    std::optional<RiverLifted> lifted;
  };
  std::optional<Outcome> apply(const ParsedRiver& parsed,
                               int64_t now_epoch);
  void seed(const ParsedRiver& parsed, int64_t now_epoch);
  // Satellite-side level change (see TsunamiTracker::noteExternal).
  void noteExternal(const std::string& river_name_jp,
                    const std::string& river_code, int level,
                    int64_t now_epoch);
  std::size_t tracked() const { return state_.size(); }
  struct Snapshot {
    std::string river_name_jp;
    std::string river_code;
    std::string pref_jp;
    int level = 1;
    std::string issued_time;
    int64_t updated_epoch = 0;
    bool sent_valid = false;  // actually broadcast (see volcano)
    int sent_level = 0;
  };
  std::vector<Snapshot> snapshots() const {
    std::vector<Snapshot> out;
    for (const auto& st : state_)
      out.push_back({st.river_name_jp, st.river_code, st.pref_jp,
                     st.level, st.issued_time, st.updated_epoch,
                     st.sent_snapshot_valid, st.sent_level});
    return out;
  }
  void restoreSent(const std::string& name_jp,
                   const std::string& river_code, bool valid,
                   int level) {
    for (auto& st : state_)
      if (st.river_name_jp == name_jp && st.river_code == river_code) {
        st.sent_snapshot_valid = valid;
        st.sent_level = level;
      }
  }

 private:
  struct State {
    std::string key;  // river name + "|" + code (Python state key)
    std::string river_name_jp;
    std::string river_code;
    std::string pref_jp;
    int level = 1;
    std::string issued_time;
    int64_t updated_epoch = 0;
    bool sent_snapshot_valid = false;
    int sent_level = 0;
  };
  std::vector<State> state_;
};

// ---- typhoon ---------------------------------------------------------------
struct ParsedTyphoon {
  bool is_test = false;  // Control Status != 通常
  TyphoonReport report;
  std::string typhoon_class_jp;  // 階級 text (台風/温帯低気圧/...)
  std::string analysis_display; // JST "YYYY/MM/DD HH:MM" (実況 DateTime)
  std::optional<int64_t> analysis_epoch;
};
// One VPTW60-65 telegram: the 実況 (analysis) MeteorologicalInfo.
std::optional<ParsedTyphoon> parseVptw(std::string_view xml);

// Previous-class retention + summary-change detection
// (_check_typhoon_changes / _send_typhoon_info_if_needed).
// apply() takes one poll batch (latest telegram per number, as
// Python's _fetch_typhoon_info returns) and returns the reports
// to send, transitions attached.  checkDissipated() returns
// dissipation transitions for typhoons missing >= 6 h.
class TyphoonTracker {
 public:
  std::vector<TyphoonReport> apply(const std::vector<ParsedTyphoon>& batch,
                                   int64_t now_epoch);
  std::vector<TyphoonReport> checkDissipated(int64_t now_epoch);
  void seed(const std::vector<ParsedTyphoon>& batch, int64_t now_epoch);
  std::size_t tracked() const { return state_.size(); }
  // DM query snapshot: last report per typhoon (Python keeps the
  // broadcast summary; Lite keeps the report it renders from).
  struct Snapshot {
    TyphoonReport report;
    std::string typhoon_class_jp;
    bool dissipated = false;
    int64_t last_seen_epoch = 0;
  };
  std::vector<Snapshot> snapshots() const {
    std::vector<Snapshot> out;
    for (const auto& st : state_)
      out.push_back({st.last_report, st.typhoon_class_jp, st.dissipated,
                     st.last_seen_epoch});
    return out;
  }

 private:
  struct State {
    std::string number;
    std::string name;
    std::string typhoon_class_jp;
    std::string summary_fingerprint;
    int64_t last_seen_epoch = 0;
    bool dissipated = false;
    int64_t dissipated_epoch = 0;
    TyphoonReport last_report;
  };
  std::vector<State> state_;
};

// ---- weather warning inputs (R8 JSON + VPWW XML) ----------------------
// Python _get_all_warnings_r8 (3973) / _handle_warning_xml_info
// (3665) / _get_xml_warning_state (3746).  Observations feed
// WeatherStateTable; merge policy lives in the caller (sketch),
// mirroring _update_weather_state_from_r8 (3453).
struct R8Result {
  std::vector<AreaObservation> areas;  // only this office's areas
  int64_t latest_epoch = 0;            // newest reportDatetime seen
};
// One office's r8/<office>.json.  Areas whose office (url_code)
// differs are ignored, as Python filters by class10->office.
// Kinds with status 解除 / 発表警報・注意報はなし are inactive.
// Later array elements overwrite earlier ones per area (Python
// processes in array order); reportEpoch is per element.
std::optional<R8Result> parseR8Json(std::string_view json,
                                    uint32_t office_code);

struct VpwwSnapshot {
  std::string region_code;  // filename region (grouping only)
  std::string vpww_code;    // VPWW55..61 primary, VPWW53 auxiliary
  int64_t report_epoch = 0;
  bool is_test = false;     // Control Status != 通常: do not ingest
  std::vector<AreaObservation> areas;      // areas with active kinds
  std::vector<uint32_t> covered;           // all monitored areas seen
  std::vector<uint32_t> unknown_areas;     // unmonitored codes (log)
};
std::optional<VpwwSnapshot> parseVpww(std::string_view xml,
                                      const std::string& region_code,
                                      const std::string& vpww_code);

// Snapshot store + state assembly (_xml_tel_snapshots /
// _get_xml_warning_state): primary VPWW55-61 wins per region,
// VPWW53 only where no primary exists; per (area,kind) primary
// first, then newest.
class XmlWarningState {
 public:
  // false when an older snapshot for (region,code) was kept.
  bool addSnapshot(VpwwSnapshot snap);
  struct Assembled {
    std::vector<AreaObservation> areas;  // covered areas, kinds merged
    std::vector<uint32_t> covered;
    // area -> newest snapshot epoch covering it
    std::vector<std::pair<uint32_t, int64_t>> area_epoch;
  };
  Assembled assemble() const;
  std::size_t snapshots() const { return snaps_.size(); }

 private:
  std::vector<VpwwSnapshot> snaps_;  // bounded by regions x codes
};

// ---- volcano event telegrams (VFVO52/54/55/56/60) -------------------
// Eruption flash (56), eruption observation (52), ashfall forecast
// rapid (54) / detailed (55), plume direction (60).  One-shot
// events with no warning level; VFVO50 level state is untouched.
// VFVO53 scheduled ashfall is not sent (undecided, 15/day).
struct ParsedVolcanoEvent {
  std::string code;              // VFVO52/54/55/56/60
  std::string volcano_name_jp;
  std::string phenomenon_jp;     // Kind Name (噴火/爆発/...), may be empty
  std::string report_display;    // JST "YYYY/MM/DD HH:MM"
  bool is_test = false;          // Control Status != 通常
};
std::optional<ParsedVolcanoEvent> parseVolcanoEvent(std::string_view xml,
                                                    const std::string& code);
// Header + body lines; volcano_en from NetRenderer::volcanoEn.
std::vector<std::string> volcanoEventLines(
    const ParsedVolcanoEvent& parsed, const std::string& volcano_en,
    const std::string& now_display);

// ---- weather disaster flash (VPBS50) ---------------------------------
// 府県気象防災速報: record-breaking short-duration heavy rain and
// linear rain band occurrence / imminent forecast.  Other VPBS50
// keywords parse as kOther and are recorded, not sent.  Legacy
// VPOA50 (record rain) parses through the same path.
struct ParsedVpbs {
  enum class Kind { kRecordRain, kLinearBand, kLinearBandForecast, kOther };
  Kind kind = Kind::kOther;
  std::vector<uint32_t> area_codes;  // Headline Information Area codes
  std::string precip_mm;             // record rain amount, may be empty
  std::string report_display;        // JST "YYYY/MM/DD HH:MM"
  bool is_test = false;              // Control Status != 通常
};
std::optional<ParsedVpbs> parseVpbs50(std::string_view xml);
// Header + body lines; area_ens resolved by the caller through
// weatherAreaEn (empty list omits the area field).
std::vector<std::string> vpbsLines(const ParsedVpbs& parsed,
                                   const std::vector<std::string>& area_ens,
                                   const std::string& now_display);

// ---- megaquake (VYSE50/60) -------------------------------------------
// VYSE50: Nankai Trough Earthquake Extra Information.
// VYSE60: Off Hokkaido/Sanriku Subsequent Earthquake Advisory.
// Both arrive in eqvol.xml.  (The old VXSE61/62 + extra.xml code
// could never fire: VXSE61/62 are earthquake reports.)
struct ParsedMegaquake {
  bool aftershock = false;  // VYSE60; false = VYSE50 Nankai
  bool lifted = false;      // 取消 / 終了 / 解除 (VYSE60)
  std::string info_type;
  std::string headline_jp;
  std::string report_display;  // JST "YYYY/MM/DD HH:MM"
  bool unknown_headline = false;
  bool is_test = false;  // Control Status != 通常
};
std::optional<ParsedMegaquake> parseMegaquake(std::string_view xml,
                                              bool aftershock);
// Header + body lines exactly as Python _handle_megaquake_info.
// now_display fills in when the telegram time is absent.
std::vector<std::string> megaquakeLines(const ParsedMegaquake& parsed,
                                        const std::string& now_display);

}  // namespace jpeq_lite

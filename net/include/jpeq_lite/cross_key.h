// cross_key.h -- cross-path (satellite vs network) duplicate
// suppression identity for JPEQ Lite.
//
// Why not the satellite content key itself: dcr::contentKey is built
// from coded fields (epicenter code, magnitude code, region code
// lists in satellite order, announcement minute) that the network
// payloads do not carry in that form, and its subject for tsunami /
// river is a constant, so even a perfect code-table join cannot make
// the two sides produce the same string for a partial satellite
// frame (5 tsunami regions of 20) versus a full network report.
// The identity here is therefore redesigned around what BOTH sides
// carry, per category (see net/dedup-gap-resolution-v0.1.md):
//
//   subject  -- the thing whose state can change (one earthquake,
//               the active tsunami episode, one volcano, one
//               river, one typhoon, one EEW event).
//   facets   -- named pieces of state within the subject, each with
//               a canonical value both sides can compute
//               (hypocenter magnitude, max intensity, per-region
//               tsunami grade, volcano level, river level,
//               typhoon analysis minute + class, ...).
//
// CrossArbiter emits a report when at least one of its facets is
// new or changed against the last emitted state of the subject, and
// suppresses it when every facet it carries is already the current
// state -- whichever path arrived first.  An upgrade, a downgrade
// (including back to a previously seen level), a correction with
// changed values and a cancellation all change a facet value, so
// they emit; an unchanged copy from the other path does not.
// A partial satellite frame whose facets are a subset of the
// network state is suppressed; a network report carrying facets
// the satellite frame had not yet covered emits (it is not the
// same report -- it carries regions/fields not yet sent).
//
// Empty identity (no facets) never suppresses: categories whose
// coded fields cannot be joined from the available sources keep
// within-path dedup only, never a guessed key.  Weather Dc10
// joined 2026-12-17: Ww/Pl/Ar verified against IS-QZSS-DCR-017
// Tables 4.1.2-39/40/41 (dcr_dict meta) and the vendored QZQSM
// dc10ar2str/dc10ww2str/dc10pl2str tables.
//
// Portable C++17, no Arduino dependency.  Bounded: at most
// kMaxSubjects subjects, kMaxFacetsPerSubject facets each; the
// oldest subject is evicted when full (its next report then emits
// as new -- the safe direction).
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace jpeq_lite {

struct CrossFacet {
  std::string subject;
  std::string name;
  std::string value;
};

struct CrossIdentity {
  std::vector<CrossFacet> facets;
  // On emit, replace each touched subject's facet set with the
  // incoming facets instead of merging (full cancellation: a later
  // re-issue of the pre-cancel state must emit again).
  bool clear_subjects = false;
  // Emit even when every facet already matches.  Only for changes
  // the facet values cannot express (volcano warning-type switch
  // at the same level, network side only); the state trackers
  // guarantee the same switch is not presented twice.
  bool force_emit = false;

  bool empty() const { return facets.empty(); }
  void add(std::string subject, std::string name, std::string value) {
    facets.push_back({std::move(subject), std::move(name),
                      std::move(value)});
  }
};

enum class CrossSource { kSatellite, kNetwork };

struct CrossDecision {
  bool emit = true;
  // Per incoming facet: true when that facet is new/changed (the
  // pipeline renders only the satellite specs whose facet is set).
  std::vector<char> facet_new;
};

class CrossArbiter {
 public:
  static constexpr std::size_t kMaxSubjects = 128;
  static constexpr std::size_t kMaxFacetsPerSubject = 160;

  // is_update (correction/cancellation/level change detected by the
  // caller) does not by itself force emission: a correction whose
  // canonical values already match the emitted state is the same
  // report arriving by the other path.  Cancellations carry a
  // changed facet value (lifted/cancelled), so they emit.
  CrossDecision offer(CrossSource src, const CrossIdentity& id,
                      bool is_update, int64_t now_sec);
  std::size_t subject_count() const { return entries_.size(); }
  // Persistent sent-state lines (2026-12-17 reboot-burst fix):
  // "C\t<subject>\t<facet>\t<value>\t<last_sec>\t<src>".
  std::string serializeState() const;
  int restoreStateLine(const std::vector<std::string>& fields);
  // Forget every subject in an identity (queue-drop rollback:
  // the report was recorded as emitted but never queued, so a
  // repeat must emit again).  Losing the prior facet values is
  // accepted on that path only; the alternative is a report
  // that never goes out at all.
  void forgetIdentity(const CrossIdentity& id);

 private:
  struct Entry {
    std::string subject;
    std::vector<std::pair<std::string, std::string>> facets;  // name,value
    int64_t last_sec = 0;
    CrossSource src = CrossSource::kSatellite;
  };
  Entry* find(const std::string& subject, int64_t now_sec);
  std::vector<Entry> entries_;
};

// ---- canonical value helpers (shared by both sides) ------------------

// FNV-1a 64, the hash of the generated name->code tables.
uint64_t fnv1a64(const std::string& text);
std::string hashHex(const std::string& text);  // 16 hex digits

// Name -> satellite code joins (net/src/cross_tables.inc, generated
// from dcr_dict.json).  nullopt when the name is not in the table:
// the caller then falls back to a name-hash subject that only
// dedups within the network path, never a guessed code.
std::optional<int> epicenterCodeForName(const std::string& name_jp);
std::optional<int> tsunamiRegionCodeForName(const std::string& name_jp);
std::optional<int> volcanoCodeForName(const std::string& name_jp);
std::optional<int> prefectureCodeForName(const std::string& name_jp);

// UTC minute key "MM/DD HH:MM" from civil fields (satellite side;
// the frame carries month/day/hour/minute only, no year).
std::string utcMinuteKey(int month, int day, int hour, int minute);
// UTC minute key from an epoch second (network side).
std::string utcMinuteKeyFromEpoch(int64_t epoch_sec);
// Parse "YYYY/MM/DD HH:MM[:SS]" (JST, P2PQuake/Wolfx display form)
// or ISO8601 "YYYY-MM-DDTHH:MM:SS+09:00" (JMA XML) to epoch seconds.
// Returns nullopt on any malformed field; never guesses a zone:
// the slash form is JST by the payload convention of its sources,
// the ISO form must carry an explicit offset or Z.
std::optional<int64_t> parseJstDisplayToEpoch(const std::string& text);
std::optional<int64_t> parseIso8601ToEpoch(const std::string& text);
// Either form above (slash JST or ISO8601), for origin-time fields
// whose exact spelling depends on the source.
std::optional<int64_t> parseTimeToEpoch(const std::string& text);

// Magnitude facet value: "ma<tenths>", "ma?" unknown, "ma>100"
// over range.  Satellite ma code is tenths directly (special codes
// >= 101 are unknown/over-range classes, see dcr_dict
// hypocenter_magnitude_special / eew_magnitude_special).
std::string magnitudeFacetValue(std::optional<double> magnitude,
                                bool over10);
std::string magnitudeFacetValueFromCode(int ma_code);
// Intensity facet value from the internal scale (10=1 .. 70=7) and
// from the satellite codes: Dc1 ul (seismic_intensity_upper) and
// Dc3 es (seismic_intensity).  Unknown classes yield "i?".
std::string intensityFacetValueFromScale(int scale);
std::string intensityFacetValueFromUpperCode(int ul_code);
std::string intensityFacetValueFromEsCode(int es_code);
// EQ max-intensity facet: Dc3 es cannot distinguish scales below 4
// (es1 = "<4"), so the network side maps scale 10-30 to "i<4" to
// collide with Dc3; scale 0 (unknown) is "i?".
std::string eqIntensityFacetValue(int scale);

// Subject builders.  `epicenter_code` nullopt falls back to the
// name hash (network-only dedup, documented).
std::string eqSubject(const std::string& origin_utc_minute,
                      std::optional<int> epicenter_code,
                      const std::string& hypocenter_name_jp);
std::string eewSubject(const std::string& origin_utc_minute,
                       std::optional<int> epicenter_code,
                       const std::string& hypocenter_name_jp);
std::string volcanoSubject(std::optional<int> volcano_code,
                           const std::string& volcano_name_jp);
std::string riverSubject(std::optional<int64_t> river_code,
                         const std::string& river_name_jp,
                         const std::string& pref_jp);
std::string typhoonSubject(int number);

// Satellite-side identity from decoded MT43 fields.  The pipeline
// fills SatFields from dcr::Mt43; net/ stays free of the
// spresense-link header.  Categories with no network counterpart
// (Dc4 Nankai, Dc6 NW-Pacific tsunami, Dc9 ashfall, Dc14 marine)
// return an empty identity: no network copy exists to collide
// with, and satellite exact dedup still applies.
struct SatFields {
  int dc = 0;
  int it = 0;  // 0 normal, 1 correction, 2 cancellation
  int at_month = 0, at_day = 0, at_hour = 0, at_minute = 0;  // UTC
  int ot_day = 0, ot_hour = 0, ot_minute = 0;   // Dc1/2/3 origin, UTC
  int ep = 0, ma = 0, ul = 0;                   // Dc1/2 (+Dc1 ul)
  int dw = 0;                                   // Dc5 warning / Dc8 warning
  int td_day = 0, td_hour = 0, td_minute = 0;   // Dc8 event time, UTC
  int vo = 0;                                   // Dc8 volcano code
  int tn = 0, dt = 0, du = 0;  // Dc12 number / ref type / elapsed h
  int ar = 0;                   // Dc10 warning state: 1 issued, 2 lifted
  int bt_day = 0, bt_hour = 0, bt_minute = 0;   // Dc12 base time, UTC
  struct Site {
    int a = 0;       // Dc3 es / Dc11 lv
    int64_t pl = 0;  // Dc3 prefecture / Dc5 region / Dc11 river code
  };
  std::vector<Site> sites;  // padding sites (pl==0) already removed
};
CrossIdentity satelliteIdentity(const SatFields& f);

// Weather kind family shared by both paths (2026-12-17).  The
// satellite Dc10 Ww table (IS-QZSS-DCR-017 Table 4.1.2-40) carries
// only special warnings (1-6), all-special (7), record rain (21),
// tornado advisory (22), landslide alert (23) and other (31);
// ordinary warnings/advisories exist only on the network side.
// Family names are the join key: e.g. network heavy-rain codes
// 10/3/43/33 and satellite Ww 2/21 are all family "rain", with
// the level facet carrying advisory/warning/urgent/special.
// Empty string = no counterpart family (flood Dc11 is separate;
// advisory-only kinds have no satellite form).
std::string weatherFamilyFromNetCode(int kind_code);
std::string weatherFamilyFromSatWw(int ww_code);
// JPEQ level of a satellite Ww code: special warnings 5,
// record rain / landslide alert 4 (network urgent equivalents
// 43/49), tornado advisory 3.  0 = no level (other/unknown).
int weatherLevelFromSatWw(int ww_code);
// Cross subject for one weather family in one forecast office:
// "wx|<office_code>|<family>".  Satellite Pl is already the
// office code; the network side maps subdivision -> office.
std::string weatherSubject(int64_t office_code, const std::string& family);

// Volcano level (1-5) from a satellite Dc8 dw code, or nullopt for
// eruption/other codes (52/62 are eruption events, not levels).
std::optional<int> volcanoLevelFromDw(int dw);
// River JPEQ level (1-5) from a satellite Dc11 lv code
// (flood_level: 1 lifted, 2 vigilance, 3 danger, 4 occurrence).
std::optional<int> riverLevelFromLv(int lv);
// Tsunami grade rank (3 major, 2 warning, 1 advisory, 0 lifted)
// from a satellite Dc5 dw code, or nullopt for other/unknown.
std::optional<int> tsunamiRankFromDw(int dw);

}  // namespace jpeq_lite

// state_store.hpp -- state persistence + startup seeding for
// JPEQ Lite (stage task C; PARITY-GAPS-v0.1.md items 2/6,
// net/inputs-spec-v0.1.md section 6).
//
// Purpose: the anti-resend state that must survive a restart, and
// the startup seeding that primes current warnings as already
// sent so a restart does not re-broadcast them.  Python parity:
// 120 s startup suppression plus seeding the current state as the
// sent snapshot (inputs-spec section 6); volcano state seeded
// from the first VFVO50 fetch, level >= 2 retained for DM replies
// but not broadcast.
//
// The core is Arduino-independent and header-only: string in,
// string out.  The LittleFS glue at the bottom is compiled only
// under ARDUINO.  This header deliberately does not include the
// net tracker headers (their include path differs between the
// net/ tree and the sketch vendor tree); the seeding wrappers are
// templates over the tracker types, and PersistedState mirrors
// the tracker State fields (see README.md in this directory for
// the field mapping and the tracker accessors that are missing).
//
// Format: versioned line text, tab-separated, percent-escaped
// string fields, CRC32 + byte-length trailer.  Corrupt input
// yields an empty state plus an error flag; deserialize never
// crashes and never returns a partial state.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace jpeq_lite {
namespace state_store {

// ---- bounds -----------------------------------------------------------
// Every section is capped.  Caps follow the tracker caps in
// net_parse.h / weather_state.h where those exist.
inline constexpr int kFormatVersion = 1;
inline constexpr std::size_t kMaxWeatherAreas = 160;   // table cap
inline constexpr std::size_t kMaxKindsPerArea = 16;    // table cap
inline constexpr std::size_t kMaxVolcanoes = 128;      // tracker cap
inline constexpr std::size_t kMaxRivers = 512;         // tracker cap
inline constexpr std::size_t kMaxTyphoons = 32;        // tracker cap
inline constexpr std::size_t kMaxTsunamiAreas = 128;   // tracker cap
inline constexpr std::size_t kProcessedCap = 512;      // hash ring
inline constexpr std::size_t kMaxMemorialKeys = 256;
inline constexpr std::size_t kMaxNameBytes = 64;       // JP names
inline constexpr std::size_t kMaxShortBytes = 32;      // pref/class/key
inline constexpr std::size_t kMaxConditionBytes = 32;
inline constexpr std::size_t kMaxTypeBytes = 64;       // warning type
inline constexpr std::size_t kMaxCodeBytes = 16;       // river code
inline constexpr std::size_t kMaxTimeBytes = 16;       // "HH:MM" etc.
inline constexpr std::size_t kMaxEventIdBytes = 128;
inline constexpr std::size_t kMaxGradeBytes = 16;
inline constexpr std::size_t kMaxSlotBytes = 32;
// 0.2.20 restart-survival sections (additive tags; files without
// them load as before).  Caps mirror the sketch queues: held
// startup messages 32, Discord queue depth 2, MQTT queue depth 8,
// tornado stage record 256.
inline constexpr std::size_t kMaxTornadoStages = 256;
inline constexpr std::size_t kMaxHeldMessages = 32;
inline constexpr std::size_t kMaxHeldLines = 64;
inline constexpr std::size_t kMaxHeldFacets = 128;
inline constexpr std::size_t kMaxHeldTextBytes = 1024;
inline constexpr std::size_t kMaxHeldKeyBytes = 256;
inline constexpr std::size_t kMaxDiscordCopies = 2;
inline constexpr std::size_t kMaxDiscordTextBytes = 2047;
inline constexpr std::size_t kMaxMqttCopies = 8;
inline constexpr std::size_t kMaxMqttTopicBytes = 95;
inline constexpr std::size_t kMaxMqttDataBytes = 320;
// Worst case at the caps above is roughly 155 KB of text; the
// serialized form is rejected beyond this size in both
// directions, so a damaged or foreign file cannot force a large
// allocation.
inline constexpr std::size_t kMaxSerializedBytes = 192 * 1024;
// Python TxSystem._STARTUP_SUPPRESS_SEC (inputs-spec section 6).
inline constexpr uint32_t kStartupSuppressMs = 120000;

// ---- persisted state --------------------------------------------------
// Weather: the sent snapshot only (warning kinds per area), as in
// WeatherStateTable::Area::lastSentSnapshot.  Current kinds incl.
// advisories are re-fetched at startup; the snapshot is what
// suppresses re-sends.
struct WeatherSentArea {
  uint32_t area_code = 0;          // primary subdivision code
  std::vector<int> kind_codes;     // warning kinds, 0-99
};

// Mirrors VolcanoTracker::State.  The tracker keys state by
// volcano name and does not retain the volcano code, so `code`
// is carried here for the caller (0 = unknown) and `name_jp` is
// the key that must match the tracker.
struct VolcanoPersist {
  int code = 0;
  std::string name_jp;
  int level = 1;
  int sent_level = 0;
  bool sent_valid = false;
  std::string condition;           // current condition text
  std::string sent_condition;
  std::string warning_type_jp;
  std::string sent_warning_type_jp;
  std::string issued_time;         // "HH:MM"
  int64_t updated_epoch = 0;
};

// Mirrors RiverTracker::State (key = name + "|" + river_code).
struct RiverPersist {
  std::string name_jp;
  std::string river_code;          // digits as received
  std::string pref_jp;
  int level = 1;
  int sent_level = 0;
  bool sent_valid = false;
  std::string issued_time;
  int64_t updated_epoch = 0;
};

// Mirrors TyphoonTracker::State, with the summary fingerprint
// reduced to its FNV-1a64 hash.  The tracker keeps the fingerprint
// string private (see README.md); until it exposes it, the caller
// hashes the summary text it rendered, or summaryHash() below
// over the same fields the tracker fingerprints.
struct TyphoonPersist {
  std::string number;              // "" if unknown
  std::string name;
  std::string class_jp;
  uint64_t summary_hash = 0;
  int64_t last_seen_epoch = 0;
  bool dissipated = false;
  int64_t dissipated_epoch = 0;
};

// Mirrors TsunamiTracker grades_ + issue_epoch_ + last_event_id_.
struct TsunamiAreaPersist {
  std::string name_jp;
  std::string grade;               // MajorWarning/Warning/Advisory/Watch
  int region_code = 0;
};
struct TsunamiPersist {
  std::vector<TsunamiAreaPersist> areas;  // empty = not active
  std::string event_id;
  int64_t issue_epoch = 0;
};

// Tornado advisory stage per (office|validity) key: 50 advisory,
// 51 sighting.  Persisted so a reboot cannot resend a stage that
// already went out under a different feed entry id.
struct TornadoStagePersist {
  std::string key;
  int stage = 0;
};

// A rendered network message held during the startup suppression
// window.  Its tracker sent-snapshot is already recorded when it
// is held, so without this record a reboot inside the window
// would lose the message for good (no re-reception recovery).
struct HeldMessagePersist {
  struct Line { int priority = 7; std::string text; };
  struct Facet {
    std::string subject, name, value;
  };
  int dc = 0;
  bool is_test = false;
  bool is_update = false;
  bool clear_subjects = false;
  bool force_emit = false;
  std::string source_tag;
  std::string subject_key;
  std::string content_key;
  std::vector<Line> lines;
  std::vector<Facet> facets;
};

// Queued Discord/MQTT copies.  The LoRa chunk has already gone
// out when a copy queues, so a reboot would lose the copy with
// no recovery path; the queue mirrors are persisted instead.
struct DiscordCopyPersist {
  bool urgent = false;
  std::string text;
};
struct MqttCopyPersist {
  int priority = 7;
  std::string topic;
  std::vector<uint8_t> data;  // envelope bytes
};

struct PersistedState {
  int64_t saved_epoch = 0;         // when serialize() was called
  std::vector<WeatherSentArea> weather_sent;
  std::vector<VolcanoPersist> volcanoes;
  std::vector<RiverPersist> rivers;
  std::vector<TyphoonPersist> typhoons;
  TsunamiPersist tsunami;
  // Processed feed entry id hashes, oldest first, ring of
  // kProcessedCap.  Same FNV-1a64 as ProcessedIds in net_parse.h.
  std::vector<uint64_t> processed_hashes;
  // Memorial broadcast keys already sent, oldest first, e.g.
  // "2026:<event-id>".  Year is part of the key, so the same
  // memorial sends again next year.
  std::vector<std::string> memorial_sent_keys;
  // Scheduled test broadcast ([[SCH_TX]] 9/12/15/18/21h): last
  // slot sent, e.g. "2026-12-13T15", "" = none yet.
  std::string scheduled_test_last_slot;
  int64_t scheduled_test_last_epoch = 0;
  std::vector<TornadoStagePersist> tornado_stages;
  std::vector<HeldMessagePersist> held_messages;
  std::vector<DiscordCopyPersist> discord_copies;
  std::vector<MqttCopyPersist> mqtt_copies;
  // Last watchdog stale task (name/age/epoch), recorded when the
  // housekeep liveness watch first names it, so the record can
  // be read after the watchdog reboot it precedes.
  std::string wdt_stale_task;
  int64_t wdt_stale_age_sec = 0;
  int64_t wdt_stale_epoch = 0;

  bool empty() const {
    return weather_sent.empty() && volcanoes.empty() &&
           rivers.empty() && typhoons.empty() &&
           tsunami.areas.empty() && processed_hashes.empty() &&
           memorial_sent_keys.empty() &&
           scheduled_test_last_slot.empty() &&
           tornado_stages.empty() && held_messages.empty() &&
           discord_copies.empty() && mqtt_copies.empty() &&
           wdt_stale_task.empty();
  }
};

// ---- hashes -----------------------------------------------------------
// FNV-1a 64, identical constants to cross_key.cpp fnv1a64(), so
// hashes stored here match ProcessedIds hashes for the same id.
inline uint64_t fnv1a64(std::string_view text) {
  uint64_t h = 14695981039346656037ULL;
  for (char c : text) {
    h ^= static_cast<unsigned char>(c);
    h *= 1099511628211ULL;
  }
  return h;
}

// CRC-32 (IEEE 802.3, reflected).  The table is a compile-time
// constant (0.2.21): the first-use initialisation it replaces
// had no synchronisation, and crc32 is reachable from more
// than one task.
inline uint32_t crc32(std::string_view data) {
  struct Table {
    uint32_t v[256];
    constexpr Table() : v{} {
      for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (int k = 0; k < 8; ++k)
          c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        v[i] = c;
      }
    }
  };
  static constexpr Table table;
  uint32_t crc = 0xFFFFFFFFu;
  for (char ch : data)
    crc = table.v[(crc ^ static_cast<unsigned char>(ch)) & 0xFF] ^
          (crc >> 8);
  return crc ^ 0xFFFFFFFFu;
}

// Hash for a typhoon summary: caller passes the summary text (or
// the tracker fingerprint string if/when it is exposed).
inline uint64_t summaryHash(std::string_view summary) {
  return fnv1a64(summary);
}

// ---- processed-id hash ring -------------------------------------------
// Standalone ring with export/import, for callers that persist
// processed_hashes.  ProcessedIds (net_parse.h) has the same
// semantics but no hash export/import; see README.md.
class ProcessedHashRing {
 public:
  explicit ProcessedHashRing(std::size_t cap = kProcessedCap)
      : cap_(cap == 0 ? 1 : cap) {}
  // true when newly recorded, false when already present.
  bool recordId(std::string_view id) { return recordHash(fnv1a64(id)); }
  bool recordHash(uint64_t h) {
    if (containsHash(h)) return false;
    if (ring_.size() < cap_) {
      ring_.push_back(h);
    } else {
      ring_[next_] = h;
      next_ = (next_ + 1) % cap_;
    }
    return true;
  }
  bool containsId(std::string_view id) const {
    return containsHash(fnv1a64(id));
  }
  bool containsHash(uint64_t h) const {
    return std::find(ring_.begin(), ring_.end(), h) != ring_.end();
  }
  std::size_t size() const { return ring_.size(); }
  void clear() { ring_.clear(); next_ = 0; }
  // Oldest first (the order serialize() writes).
  std::vector<uint64_t> hashes() const {
    if (ring_.size() < cap_) return ring_;
    std::vector<uint64_t> out;
    out.reserve(ring_.size());
    for (std::size_t i = 0; i < ring_.size(); ++i)
      out.push_back(ring_[(next_ + i) % cap_]);
    return out;
  }
  // Replace contents from oldest-first hashes; keeps the newest
  // cap_ entries, duplicates dropped keeping the newest position.
  void load(const std::vector<uint64_t>& oldest_first) {
    clear();
    for (uint64_t h : oldest_first) {
      auto it = std::find(ring_.begin(), ring_.end(), h);
      if (it != ring_.end()) ring_.erase(it);
      if (ring_.size() >= cap_) ring_.erase(ring_.begin());
      ring_.push_back(h);
    }
    next_ = 0;
  }

 private:
  std::size_t cap_;
  std::vector<uint64_t> ring_;
  std::size_t next_ = 0;
};

// ---- memorial / scheduled-test helpers --------------------------------
inline bool memorialAlreadySent(const PersistedState& st,
                                const std::string& year_key) {
  return std::find(st.memorial_sent_keys.begin(),
                   st.memorial_sent_keys.end(),
                   year_key) != st.memorial_sent_keys.end();
}
// Records the key, evicting oldest beyond kMaxMemorialKeys.
// Returns false when the key was already present.
inline bool markMemorialSent(PersistedState& st,
                             const std::string& year_key) {
  if (memorialAlreadySent(st, year_key)) return false;
  st.memorial_sent_keys.push_back(year_key);
  while (st.memorial_sent_keys.size() > kMaxMemorialKeys)
    st.memorial_sent_keys.erase(st.memorial_sent_keys.begin());
  return true;
}
inline bool scheduledTestAlreadySent(const PersistedState& st,
                                     const std::string& slot) {
  return !slot.empty() && st.scheduled_test_last_slot == slot;
}
inline void markScheduledTestSent(PersistedState& st,
                                  const std::string& slot,
                                  int64_t epoch) {
  st.scheduled_test_last_slot = slot;
  st.scheduled_test_last_epoch = epoch;
}

// ---- serialize / deserialize ------------------------------------------
struct SerializeResult {
  bool ok = false;
  std::string text;    // empty when ok is false
  std::string error;   // empty when ok is true
};
struct DeserializeResult {
  bool ok = false;
  bool error = false;  // true on corrupt/foreign input
  PersistedState state;  // empty unless ok
  std::string error_message;
};

namespace detail {

inline bool validString(const std::string& s, std::size_t max_bytes) {
  if (s.size() > max_bytes) return false;
  for (unsigned char c : s) {
    // Tab/CR/LF are allowed: escapeField percent-encodes them.
    // Other controls and NUL are rejected.
    if ((c < 0x20 && c != '\t' && c != '\n' && c != '\r') || c == 0x7F)
      return false;
  }
  return true;
}

// Percent-escape %, tab, CR, LF, controls, DEL.  Empty string is
// written as %00 so trailing fields stay visible in the file.
// UTF-8 bytes (>= 0x80) pass through unchanged.
inline std::string escapeField(const std::string& s) {
  if (s.empty()) return "%00";
  static const char* hex = "0123456789ABCDEF";
  std::string out;
  out.reserve(s.size());
  for (unsigned char c : s) {
    if (c == '%' || c < 0x20 || c == 0x7F) {
      out += '%';
      out += hex[c >> 4];
      out += hex[c & 0xF];
    } else {
      out += static_cast<char>(c);
    }
  }
  return out;
}

inline bool unescapeField(std::string_view f, std::string& out) {
  out.clear();
  if (f == "%00") return true;  // empty marker
  for (std::size_t i = 0; i < f.size(); ++i) {
    char c = f[i];
    if (c != '%') {
      unsigned char u = static_cast<unsigned char>(c);
      if (u < 0x20 || u == 0x7F) return false;
      out += c;
      continue;
    }
    if (i + 2 >= f.size()) return false;
    auto nib = [](char x) -> int {
      if (x >= '0' && x <= '9') return x - '0';
      if (x >= 'A' && x <= 'F') return x - 'A' + 10;
      if (x >= 'a' && x <= 'f') return x - 'a' + 10;
      return -1;
    };
    int hi = nib(f[i + 1]), lo = nib(f[i + 2]);
    if (hi < 0 || lo < 0) return false;
    unsigned char u = static_cast<unsigned char>((hi << 4) | lo);
    if (u == 0) return false;  // %00 only as the whole field
    if (u < 0x20 && u != '\t' && u != '\n' && u != '\r') return false;
    if (u == 0x7F) return false;
    out += static_cast<char>(u);
    i += 2;
  }
  return true;
}

inline void appendInt(std::string& out, int64_t v) {
  out += std::to_string(v);
}
inline void appendHex(std::string& out, uint64_t v, int digits) {
  static const char* hex = "0123456789abcdef";
  for (int i = digits - 1; i >= 0; --i)
    out += hex[(v >> (i * 4)) & 0xF];
}

// Strict integer: optional '-', digits only, range-checked.
inline bool parseInt(std::string_view f, int64_t lo, int64_t hi,
                     int64_t& out) {
  if (f.empty() || f.size() > 19) return false;
  bool neg = false;
  std::size_t i = 0;
  if (f[0] == '-') { neg = true; i = 1; if (f.size() == 1) return false; }
  uint64_t acc = 0;
  for (; i < f.size(); ++i) {
    if (f[i] < '0' || f[i] > '9') return false;
    unsigned d = static_cast<unsigned>(f[i] - '0');
    if (acc > (UINT64_MAX - d) / 10) return false;
    acc = acc * 10 + d;
  }
  int64_t v;
  if (neg) {
    if (acc > static_cast<uint64_t>(INT64_MAX) + 1) return false;
    v = (acc == static_cast<uint64_t>(INT64_MAX) + 1)
            ? INT64_MIN
            : -static_cast<int64_t>(acc);
  } else {
    if (acc > static_cast<uint64_t>(INT64_MAX)) return false;
    v = static_cast<int64_t>(acc);
  }
  if (v < lo || v > hi) return false;
  out = v;
  return true;
}

inline bool parseHex(std::string_view f, int digits, uint64_t& out) {
  if (static_cast<int>(f.size()) != digits) return false;
  uint64_t acc = 0;
  for (char c : f) {
    int n;
    if (c >= '0' && c <= '9') n = c - '0';
    else if (c >= 'a' && c <= 'f') n = c - 'a' + 10;
    else if (c >= 'A' && c <= 'F') n = c - 'A' + 10;
    else return false;
    acc = (acc << 4) | static_cast<uint64_t>(n);
  }
  out = acc;
  return true;
}

inline std::vector<std::string_view> splitTabs(std::string_view line) {
  std::vector<std::string_view> out;
  std::size_t start = 0;
  for (;;) {
    std::size_t tab = line.find('\t', start);
    if (tab == std::string_view::npos) {
      out.push_back(line.substr(start));
      return out;
    }
    out.push_back(line.substr(start, tab - start));
    start = tab + 1;
  }
}

inline SerializeResult fail(const char* msg) {
  SerializeResult r;
  r.ok = false;
  r.error = msg;
  return r;
}

}  // namespace detail

// Serialize.  Validation mirrors deserialize: out-of-bound or
// out-of-range input fails (ok=false, no text) rather than
// writing a file that would be rejected on load, except the two
// ring sections, which keep their newest entries
// (processed_hashes -> kProcessedCap, memorial -> cap).
// Weather areas with no kinds are omitted; kind codes are sorted
// and deduplicated.  Duplicate keys elsewhere fail.
inline SerializeResult serialize(const PersistedState& st) {
  using namespace detail;
  if (st.weather_sent.size() > kMaxWeatherAreas)
    return fail("weather areas over cap");
  if (st.volcanoes.size() > kMaxVolcanoes)
    return fail("volcanoes over cap");
  if (st.rivers.size() > kMaxRivers) return fail("rivers over cap");
  if (st.typhoons.size() > kMaxTyphoons)
    return fail("typhoons over cap");
  if (st.tsunami.areas.size() > kMaxTsunamiAreas)
    return fail("tsunami areas over cap");
  if (!validString(st.tsunami.event_id, kMaxEventIdBytes))
    return fail("tsunami event id invalid");
  if (!validString(st.scheduled_test_last_slot, kMaxSlotBytes))
    return fail("scheduled slot invalid");

  std::string out;
  out.reserve(4096);
  out += "JPEQLITE-STATE\t";
  appendInt(out, kFormatVersion);
  out += "\nsaved\t";
  appendInt(out, st.saved_epoch);
  out += '\n';

  std::vector<uint32_t> seen_areas;
  for (const WeatherSentArea& a : st.weather_sent) {
    if (a.area_code == 0 || a.area_code > 9999999)
      return fail("weather area code out of range");
    if (std::find(seen_areas.begin(), seen_areas.end(), a.area_code) !=
        seen_areas.end())
      return fail("duplicate weather area");
    seen_areas.push_back(a.area_code);
    std::vector<int> kinds = a.kind_codes;
    std::sort(kinds.begin(), kinds.end());
    kinds.erase(std::unique(kinds.begin(), kinds.end()), kinds.end());
    if (kinds.empty()) continue;
    if (kinds.size() > kMaxKindsPerArea)
      return fail("weather kinds over cap");
    for (int k : kinds)
      if (k < 0 || k > 99) return fail("weather kind out of range");
    out += "W\t";
    appendInt(out, a.area_code);
    out += '\t';
    for (std::size_t i = 0; i < kinds.size(); ++i) {
      if (i) out += ',';
      appendInt(out, kinds[i]);
    }
    out += '\n';
  }

  std::vector<std::string> seen_volcano;
  for (const VolcanoPersist& v : st.volcanoes) {
    if (v.code < 0 || v.code > 999999) return fail("volcano code range");
    if (v.level < 0 || v.level > 5 || v.sent_level < 0 ||
        v.sent_level > 5)
      return fail("volcano level range");
    if (v.name_jp.empty() || !validString(v.name_jp, kMaxNameBytes) ||
        !validString(v.condition, kMaxConditionBytes) ||
        !validString(v.sent_condition, kMaxConditionBytes) ||
        !validString(v.warning_type_jp, kMaxTypeBytes) ||
        !validString(v.sent_warning_type_jp, kMaxTypeBytes) ||
        !validString(v.issued_time, kMaxTimeBytes))
      return fail("volcano string invalid");
    if (std::find(seen_volcano.begin(), seen_volcano.end(), v.name_jp) !=
        seen_volcano.end())
      return fail("duplicate volcano");
    seen_volcano.push_back(v.name_jp);
    out += "V\t";
    appendInt(out, v.code); out += '\t';
    appendInt(out, v.level); out += '\t';
    appendInt(out, v.sent_level); out += '\t';
    out += v.sent_valid ? '1' : '0'; out += '\t';
    appendInt(out, v.updated_epoch); out += '\t';
    out += escapeField(v.name_jp); out += '\t';
    out += escapeField(v.condition); out += '\t';
    out += escapeField(v.sent_condition); out += '\t';
    out += escapeField(v.warning_type_jp); out += '\t';
    out += escapeField(v.sent_warning_type_jp); out += '\t';
    out += escapeField(v.issued_time);
    out += '\n';
  }

  std::vector<std::string> seen_river;
  for (const RiverPersist& r : st.rivers) {
    if (r.level < 0 || r.level > 5 || r.sent_level < 0 ||
        r.sent_level > 5)
      return fail("river level range");
    if (r.name_jp.empty() || !validString(r.name_jp, kMaxNameBytes) ||
        !validString(r.river_code, kMaxCodeBytes) ||
        !validString(r.pref_jp, kMaxShortBytes) ||
        !validString(r.issued_time, kMaxTimeBytes))
      return fail("river string invalid");
    std::string key = r.name_jp + "|" + r.river_code;
    if (std::find(seen_river.begin(), seen_river.end(), key) !=
        seen_river.end())
      return fail("duplicate river");
    seen_river.push_back(key);
    out += "R\t";
    appendInt(out, r.level); out += '\t';
    appendInt(out, r.sent_level); out += '\t';
    out += r.sent_valid ? '1' : '0'; out += '\t';
    appendInt(out, r.updated_epoch); out += '\t';
    out += escapeField(r.name_jp); out += '\t';
    out += escapeField(r.river_code); out += '\t';
    out += escapeField(r.pref_jp); out += '\t';
    out += escapeField(r.issued_time);
    out += '\n';
  }

  std::vector<std::string> seen_typhoon;
  for (const TyphoonPersist& t : st.typhoons) {
    if (!validString(t.number, kMaxCodeBytes) ||
        !validString(t.name, kMaxNameBytes) ||
        !validString(t.class_jp, kMaxShortBytes))
      return fail("typhoon string invalid");
    std::string key = t.number.empty() ? ("name:" + t.name)
                                       : ("no:" + t.number);
    if (std::find(seen_typhoon.begin(), seen_typhoon.end(), key) !=
        seen_typhoon.end())
      return fail("duplicate typhoon");
    seen_typhoon.push_back(key);
    out += "T\t";
    appendHex(out, t.summary_hash, 16); out += '\t';
    appendInt(out, t.last_seen_epoch); out += '\t';
    out += t.dissipated ? '1' : '0'; out += '\t';
    appendInt(out, t.dissipated_epoch); out += '\t';
    out += escapeField(t.number); out += '\t';
    out += escapeField(t.name); out += '\t';
    out += escapeField(t.class_jp);
    out += '\n';
  }

  if (!st.tsunami.areas.empty() || !st.tsunami.event_id.empty()) {
    out += "S\t";
    appendInt(out, st.tsunami.issue_epoch); out += '\t';
    out += escapeField(st.tsunami.event_id);
    out += '\n';
    std::vector<std::string> seen_tsu;
    for (const TsunamiAreaPersist& a : st.tsunami.areas) {
      if (a.region_code < 0 || a.region_code > 999999)
        return fail("tsunami region code range");
      if (a.name_jp.empty() || !validString(a.name_jp, kMaxNameBytes) ||
          a.grade.empty() || !validString(a.grade, kMaxGradeBytes))
        return fail("tsunami string invalid");
      for (char c : a.grade)
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')))
          return fail("tsunami grade charset");
      if (std::find(seen_tsu.begin(), seen_tsu.end(), a.name_jp) !=
          seen_tsu.end())
        return fail("duplicate tsunami area");
      seen_tsu.push_back(a.name_jp);
      out += "A\t";
      appendInt(out, a.region_code); out += '\t';
      out += escapeField(a.grade); out += '\t';
      out += escapeField(a.name_jp);
      out += '\n';
    }
  }

  {
    std::size_t begin = st.processed_hashes.size() > kProcessedCap
                            ? st.processed_hashes.size() - kProcessedCap
                            : 0;
    std::vector<uint64_t> seen;
    for (std::size_t i = begin; i < st.processed_hashes.size(); ++i) {
      uint64_t h = st.processed_hashes[i];
      if (std::find(seen.begin(), seen.end(), h) != seen.end()) continue;
      seen.push_back(h);
      out += "P\t";
      appendHex(out, h, 16);
      out += '\n';
    }
  }

  {
    std::vector<std::string> keys;
    for (const std::string& k : st.memorial_sent_keys) {
      if (k.empty() || !validString(k, kMaxNameBytes))
        return fail("memorial key invalid");
      auto it = std::find(keys.begin(), keys.end(), k);
      if (it != keys.end()) keys.erase(it);
      keys.push_back(k);
    }
    std::size_t begin =
        keys.size() > kMaxMemorialKeys ? keys.size() - kMaxMemorialKeys : 0;
    for (std::size_t i = begin; i < keys.size(); ++i) {
      out += "M\t";
      out += escapeField(keys[i]);
      out += '\n';
    }
  }

  if (st.tornado_stages.size() > kMaxTornadoStages)
    return fail("tornado stages over cap");
  for (const TornadoStagePersist& t : st.tornado_stages) {
    if (t.key.empty() || !validString(t.key, kMaxHeldKeyBytes) ||
        (t.stage != 50 && t.stage != 51))
      return fail("tornado stage invalid");
    out += "N\t";
    appendInt(out, t.stage); out += '\t';
    out += escapeField(t.key);
    out += '\n';
  }

  if (st.held_messages.size() > kMaxHeldMessages)
    return fail("held messages over cap");
  for (const HeldMessagePersist& h : st.held_messages) {
    if (h.lines.empty() || h.lines.size() > kMaxHeldLines ||
        h.facets.size() > kMaxHeldFacets || h.dc < 0 || h.dc > 99 ||
        !validString(h.source_tag, kMaxShortBytes) ||
        !validString(h.subject_key, kMaxHeldKeyBytes) ||
        !validString(h.content_key, kMaxHeldKeyBytes))
      return fail("held message invalid");
    out += "H\t";
    appendInt(out, h.dc); out += '\t';
    out += h.is_test ? '1' : '0'; out += '\t';
    out += h.is_update ? '1' : '0'; out += '\t';
    out += h.clear_subjects ? '1' : '0'; out += '\t';
    out += h.force_emit ? '1' : '0'; out += '\t';
    out += escapeField(h.source_tag); out += '\t';
    out += escapeField(h.subject_key); out += '\t';
    out += escapeField(h.content_key);
    out += '\n';
    for (const auto& line : h.lines) {
      if (line.priority < 0 || line.priority > 99 ||
          line.text.empty() ||
          !validString(line.text, kMaxHeldTextBytes))
        return fail("held line invalid");
      out += "L\t";
      appendInt(out, line.priority); out += '\t';
      out += escapeField(line.text);
      out += '\n';
    }
    for (const auto& facet : h.facets) {
      if (!validString(facet.subject, kMaxHeldKeyBytes) ||
          !validString(facet.name, kMaxHeldKeyBytes) ||
          !validString(facet.value, kMaxHeldKeyBytes))
        return fail("held facet invalid");
      out += "F\t";
      out += escapeField(facet.subject); out += '\t';
      out += escapeField(facet.name); out += '\t';
      out += escapeField(facet.value);
      out += '\n';
    }
  }

  if (st.discord_copies.size() > kMaxDiscordCopies)
    return fail("discord copies over cap");
  for (const DiscordCopyPersist& d : st.discord_copies) {
    if (d.text.empty() ||
        !validString(d.text, kMaxDiscordTextBytes))
      return fail("discord copy invalid");
    out += "D\t";
    out += d.urgent ? '1' : '0'; out += '\t';
    out += escapeField(d.text);
    out += '\n';
  }

  if (st.mqtt_copies.size() > kMaxMqttCopies)
    return fail("mqtt copies over cap");
  for (const MqttCopyPersist& q : st.mqtt_copies) {
    if (q.priority < 0 || q.priority > 99 || q.data.empty() ||
        q.data.size() > kMaxMqttDataBytes ||
        !validString(q.topic, kMaxMqttTopicBytes))
      return fail("mqtt copy invalid");
    out += "Q\t";
    appendInt(out, q.priority); out += '\t';
    out += escapeField(q.topic); out += '\t';
    for (uint8_t byte : q.data) appendHex(out, byte, 2);
    out += '\n';
  }

  if (!st.wdt_stale_task.empty()) {
    if (!validString(st.wdt_stale_task, kMaxShortBytes))
      return fail("wdt stale task invalid");
    out += "Y\t";
    appendInt(out, st.wdt_stale_age_sec); out += '\t';
    appendInt(out, st.wdt_stale_epoch); out += '\t';
    out += escapeField(st.wdt_stale_task);
    out += '\n';
  }

  if (!st.scheduled_test_last_slot.empty()) {
    out += "X\t";
    out += escapeField(st.scheduled_test_last_slot); out += '\t';
    appendInt(out, st.scheduled_test_last_epoch);
    out += '\n';
  }

  out += "end\n";
  if (out.size() + 32 > kMaxSerializedBytes)
    return fail("serialized size over cap");
  std::string trailer = "crc32\t";
  appendHex(trailer, crc32(out), 8);
  trailer += '\t';
  appendInt(trailer, static_cast<int64_t>(out.size()));
  trailer += '\n';

  SerializeResult r;
  r.ok = true;
  r.text = out + trailer;
  return r;
}

// Deserialize.  Any defect -- bad magic/version, CRC or length
// mismatch, truncation, unknown tag, out-of-range value, count
// over cap, duplicate key -- returns ok=false, error=true, and
// an empty state.  A partial state is never returned, so the
// caller falls back to first-fetch seeding (the safe direction:
// seeding suppresses, it does not broadcast).
inline DeserializeResult deserialize(std::string_view text) {
  using namespace detail;
  DeserializeResult r;
  auto failWith = [&r](const char* msg) {
    r.ok = false;
    r.error = true;
    r.state = PersistedState{};
    r.error_message = msg;
    return r;
  };
  if (text.empty()) return failWith("empty input");
  if (text.size() > kMaxSerializedBytes) return failWith("input over cap");
  if (text.back() != '\n') return failWith("truncated (no final newline)");

  struct Line { std::string_view text; std::size_t offset; };
  std::vector<Line> lines;
  for (std::size_t pos = 0; pos < text.size();) {
    std::size_t nl = text.find('\n', pos);
    if (nl == std::string_view::npos) return failWith("truncated line");
    std::string_view line = text.substr(pos, nl - pos);
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    if (line.empty()) return failWith("blank line");
    lines.push_back({line, pos});
    pos = nl + 1;
  }
  if (lines.size() < 4) return failWith("too few lines");

  // Trailer: crc32 <hex8> <byte length of everything before it>.
  // Note: the CRC span includes any CR bytes, so a file converted
  // to CRLF fails the CRC; that is intended (rewrite, not guess).
  {
    auto f = splitTabs(lines.back().text);
    uint64_t want_crc = 0;
    int64_t want_len = 0;
    if (f.size() != 3 || f[0] != "crc32" ||
        !parseHex(f[1], 8, want_crc) ||
        !parseInt(f[2], 0, static_cast<int64_t>(kMaxSerializedBytes),
                  want_len))
      return failWith("bad crc trailer");
    std::size_t span = lines.back().offset;
    if (static_cast<int64_t>(span) != want_len)
      return failWith("length mismatch");
    if (crc32(text.substr(0, span)) != want_crc)
      return failWith("crc mismatch");
  }
  lines.pop_back();
  if (lines.back().text != "end") return failWith("missing end line");
  lines.pop_back();
  if (lines.size() < 2) return failWith("too few lines");

  {
    auto f = splitTabs(lines[0].text);
    int64_t version = 0;
    if (f.size() != 2 || f[0] != "JPEQLITE-STATE" ||
        !parseInt(f[1], 0, 9999, version))
      return failWith("bad magic");
    if (version != kFormatVersion)
      return failWith("unsupported format version");
  }

  PersistedState st;
  bool seen_saved = false, seen_tsunami = false, seen_sched = false;
  bool seen_wdt = false;
  std::vector<uint64_t> processed_raw;

  for (std::size_t li = 1; li < lines.size(); ++li) {
    auto f = splitTabs(lines[li].text);
    std::string_view tag = f[0];
    int64_t a = 0, b = 0, c = 0, d = 0, e = 0;
    std::string s1, s2, s3, s4, s5, s6;
    if (tag == "saved") {
      if (seen_saved || f.size() != 2 ||
          !parseInt(f[1], INT64_MIN, INT64_MAX, a))
        return failWith("bad saved line");
      seen_saved = true;
      st.saved_epoch = a;
    } else if (tag == "W") {
      // W <area> <kind,kind,...>
      if (f.size() != 3 || !parseInt(f[1], 1, 9999999, a))
        return failWith("bad weather line");
      if (st.weather_sent.size() >= kMaxWeatherAreas)
        return failWith("weather areas over cap");
      for (const auto& w : st.weather_sent)
        if (w.area_code == static_cast<uint32_t>(a))
          return failWith("duplicate weather area");
      WeatherSentArea area;
      area.area_code = static_cast<uint32_t>(a);
      std::string_view kinds = f[2];
      if (kinds.empty()) return failWith("weather kinds empty");
      for (std::size_t pos = 0;;) {
        std::size_t comma = kinds.find(',', pos);
        std::string_view one = comma == std::string_view::npos
                                   ? kinds.substr(pos)
                                   : kinds.substr(pos, comma - pos);
        if (!parseInt(one, 0, 99, b)) return failWith("bad weather kind");
        if (std::find(area.kind_codes.begin(), area.kind_codes.end(),
                      static_cast<int>(b)) != area.kind_codes.end())
          return failWith("duplicate weather kind");
        area.kind_codes.push_back(static_cast<int>(b));
        if (area.kind_codes.size() > kMaxKindsPerArea)
          return failWith("weather kinds over cap");
        if (comma == std::string_view::npos) break;
        pos = comma + 1;
        if (pos >= kinds.size()) return failWith("bad weather kinds");
      }
      st.weather_sent.push_back(std::move(area));
    } else if (tag == "V") {
      // V <code> <level> <sent> <valid> <updated> <name>
      //   <condition> <sent_condition> <type> <sent_type> <issued>
      if (f.size() != 12 || !parseInt(f[1], 0, 999999, a) ||
          !parseInt(f[2], 0, 5, b) || !parseInt(f[3], 0, 5, c) ||
          !parseInt(f[4], 0, 1, d) ||
          !parseInt(f[5], INT64_MIN, INT64_MAX, e) ||
          !unescapeField(f[6], s1) || !unescapeField(f[7], s2) ||
          !unescapeField(f[8], s3) || !unescapeField(f[9], s4) ||
          !unescapeField(f[10], s5) || !unescapeField(f[11], s6))
        return failWith("bad volcano line");
      if (st.volcanoes.size() >= kMaxVolcanoes)
        return failWith("volcanoes over cap");
      if (s1.empty() || !validString(s1, kMaxNameBytes) ||
          !validString(s2, kMaxConditionBytes) ||
          !validString(s3, kMaxConditionBytes) ||
          !validString(s4, kMaxTypeBytes) ||
          !validString(s5, kMaxTypeBytes) ||
          !validString(s6, kMaxTimeBytes))
        return failWith("volcano string invalid");
      for (const auto& v : st.volcanoes)
        if (v.name_jp == s1) return failWith("duplicate volcano");
      VolcanoPersist v;
      v.code = static_cast<int>(a);
      v.level = static_cast<int>(b);
      v.sent_level = static_cast<int>(c);
      v.sent_valid = d != 0;
      v.updated_epoch = e;
      v.name_jp = s1;
      v.condition = s2;
      v.sent_condition = s3;
      v.warning_type_jp = s4;
      v.sent_warning_type_jp = s5;
      v.issued_time = s6;
      st.volcanoes.push_back(std::move(v));
    } else if (tag == "R") {
      // R <level> <sent> <valid> <updated> <name> <code> <pref>
      //   <issued>
      if (f.size() != 9 || !parseInt(f[1], 0, 5, a) ||
          !parseInt(f[2], 0, 5, b) || !parseInt(f[3], 0, 1, c) ||
          !parseInt(f[4], INT64_MIN, INT64_MAX, d) ||
          !unescapeField(f[5], s1) || !unescapeField(f[6], s2) ||
          !unescapeField(f[7], s3) || !unescapeField(f[8], s4))
        return failWith("bad river line");
      if (st.rivers.size() >= kMaxRivers)
        return failWith("rivers over cap");
      if (s1.empty() || !validString(s1, kMaxNameBytes) ||
          !validString(s2, kMaxCodeBytes) ||
          !validString(s3, kMaxShortBytes) ||
          !validString(s4, kMaxTimeBytes))
        return failWith("river string invalid");
      for (const auto& rv : st.rivers)
        if (rv.name_jp == s1 && rv.river_code == s2)
          return failWith("duplicate river");
      RiverPersist rv;
      rv.level = static_cast<int>(a);
      rv.sent_level = static_cast<int>(b);
      rv.sent_valid = c != 0;
      rv.updated_epoch = d;
      rv.name_jp = s1;
      rv.river_code = s2;
      rv.pref_jp = s3;
      rv.issued_time = s4;
      st.rivers.push_back(std::move(rv));
    } else if (tag == "T") {
      // T <hash16> <last_seen> <dissipated> <dissipated_epoch>
      //   <number> <name> <class>
      uint64_t hash = 0;
      if (f.size() != 8 || !parseHex(f[1], 16, hash) ||
          !parseInt(f[2], INT64_MIN, INT64_MAX, a) ||
          !parseInt(f[3], 0, 1, b) ||
          !parseInt(f[4], INT64_MIN, INT64_MAX, c) ||
          !unescapeField(f[5], s1) || !unescapeField(f[6], s2) ||
          !unescapeField(f[7], s3))
        return failWith("bad typhoon line");
      if (st.typhoons.size() >= kMaxTyphoons)
        return failWith("typhoons over cap");
      if (!validString(s1, kMaxCodeBytes) ||
          !validString(s2, kMaxNameBytes) ||
          !validString(s3, kMaxShortBytes))
        return failWith("typhoon string invalid");
      for (const auto& t : st.typhoons) {
        bool same = s1.empty() ? (t.number.empty() && t.name == s2)
                               : (t.number == s1);
        if (same) return failWith("duplicate typhoon");
      }
      TyphoonPersist t;
      t.summary_hash = hash;
      t.last_seen_epoch = a;
      t.dissipated = b != 0;
      t.dissipated_epoch = c;
      t.number = s1;
      t.name = s2;
      t.class_jp = s3;
      st.typhoons.push_back(std::move(t));
    } else if (tag == "S") {
      // S <issue_epoch> <event_id>
      if (seen_tsunami || f.size() != 3 ||
          !parseInt(f[1], INT64_MIN, INT64_MAX, a) ||
          !unescapeField(f[2], s1) ||
          !validString(s1, kMaxEventIdBytes))
        return failWith("bad tsunami line");
      seen_tsunami = true;
      st.tsunami.issue_epoch = a;
      st.tsunami.event_id = s1;
    } else if (tag == "A") {
      // A <region_code> <grade> <name>
      if (!seen_tsunami || f.size() != 4 ||
          !parseInt(f[1], 0, 999999, a) ||
          !unescapeField(f[2], s1) || !unescapeField(f[3], s2))
        return failWith("bad tsunami area line");
      if (st.tsunami.areas.size() >= kMaxTsunamiAreas)
        return failWith("tsunami areas over cap");
      if (s2.empty() || !validString(s2, kMaxNameBytes) ||
          s1.empty() || !validString(s1, kMaxGradeBytes))
        return failWith("tsunami string invalid");
      for (char ch : s1)
        if (!((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z')))
          return failWith("tsunami grade charset");
      for (const auto& ar : st.tsunami.areas)
        if (ar.name_jp == s2) return failWith("duplicate tsunami area");
      TsunamiAreaPersist ar;
      ar.region_code = static_cast<int>(a);
      ar.grade = s1;
      ar.name_jp = s2;
      st.tsunami.areas.push_back(std::move(ar));
    } else if (tag == "P") {
      uint64_t hash = 0;
      if (f.size() != 2 || !parseHex(f[1], 16, hash))
        return failWith("bad processed line");
      if (processed_raw.size() > kProcessedCap * 4)
        return failWith("processed lines over cap");
      processed_raw.push_back(hash);
    } else if (tag == "M") {
      if (f.size() != 2 || !unescapeField(f[1], s1) || s1.empty() ||
          !validString(s1, kMaxNameBytes))
        return failWith("bad memorial line");
      if (st.memorial_sent_keys.size() >= kMaxMemorialKeys)
        return failWith("memorial keys over cap");
      if (memorialAlreadySent(st, s1))
        return failWith("duplicate memorial key");
      st.memorial_sent_keys.push_back(s1);
    } else if (tag == "N") {
      // N <stage> <key>
      if (f.size() != 3 || !parseInt(f[1], 50, 51, a) ||
          !unescapeField(f[2], s1) || s1.empty() ||
          !validString(s1, kMaxHeldKeyBytes))
        return failWith("bad tornado stage line");
      if (st.tornado_stages.size() >= kMaxTornadoStages)
        return failWith("tornado stages over cap");
      bool dup = false;
      for (auto& t : st.tornado_stages)
        if (t.key == s1) {
          if (a > t.stage) t.stage = static_cast<int>(a);
          dup = true;
        }
      if (!dup)
        st.tornado_stages.push_back({s1, static_cast<int>(a)});
    } else if (tag == "H") {
      // H <dc> <test> <update> <clear> <force> <source>
      //   <subject> <content>; L/F lines follow.
      int64_t dc = 0, t1 = 0, t2 = 0, t3 = 0, t4 = 0;
      if (f.size() != 9 || !parseInt(f[1], 0, 99, dc) ||
          !parseInt(f[2], 0, 1, t1) || !parseInt(f[3], 0, 1, t2) ||
          !parseInt(f[4], 0, 1, t3) || !parseInt(f[5], 0, 1, t4) ||
          !unescapeField(f[6], s1) || !unescapeField(f[7], s2) ||
          !unescapeField(f[8], s3) ||
          !validString(s1, kMaxShortBytes) ||
          !validString(s2, kMaxHeldKeyBytes) ||
          !validString(s3, kMaxHeldKeyBytes))
        return failWith("bad held message line");
      if (st.held_messages.size() >= kMaxHeldMessages)
        return failWith("held messages over cap");
      HeldMessagePersist h;
      h.dc = static_cast<int>(dc);
      h.is_test = t1 != 0;
      h.is_update = t2 != 0;
      h.clear_subjects = t3 != 0;
      h.force_emit = t4 != 0;
      h.source_tag = s1;
      h.subject_key = s2;
      h.content_key = s3;
      st.held_messages.push_back(std::move(h));
    } else if (tag == "L") {
      // L <priority> <text> (belongs to the last H line)
      if (st.held_messages.empty() || f.size() != 3 ||
          !parseInt(f[1], 0, 99, a) || !unescapeField(f[2], s1) ||
          s1.empty() || !validString(s1, kMaxHeldTextBytes))
        return failWith("bad held line");
      auto& lines = st.held_messages.back().lines;
      if (lines.size() >= kMaxHeldLines)
        return failWith("held lines over cap");
      lines.push_back({static_cast<int>(a), s1});
    } else if (tag == "F") {
      // F <subject> <name> <value> (belongs to the last H line)
      if (st.held_messages.empty() || f.size() != 4 ||
          !unescapeField(f[1], s1) || !unescapeField(f[2], s2) ||
          !unescapeField(f[3], s3) ||
          !validString(s1, kMaxHeldKeyBytes) ||
          !validString(s2, kMaxHeldKeyBytes) ||
          !validString(s3, kMaxHeldKeyBytes))
        return failWith("bad held facet line");
      auto& facets = st.held_messages.back().facets;
      if (facets.size() >= kMaxHeldFacets)
        return failWith("held facets over cap");
      facets.push_back({s1, s2, s3});
    } else if (tag == "D") {
      // D <urgent> <text>
      if (f.size() != 3 || !parseInt(f[1], 0, 1, a) ||
          !unescapeField(f[2], s1) || s1.empty() ||
          !validString(s1, kMaxDiscordTextBytes))
        return failWith("bad discord copy line");
      if (st.discord_copies.size() >= kMaxDiscordCopies)
        return failWith("discord copies over cap");
      st.discord_copies.push_back({a != 0, s1});
    } else if (tag == "Q") {
      // Q <priority> <topic> <hex data>
      if (f.size() != 4 || !parseInt(f[1], 0, 99, a) ||
          !unescapeField(f[2], s1) ||
          !validString(s1, kMaxMqttTopicBytes) ||
          f[3].empty() || f[3].size() % 2 != 0 ||
          f[3].size() / 2 > kMaxMqttDataBytes)
        return failWith("bad mqtt copy line");
      if (st.mqtt_copies.size() >= kMaxMqttCopies)
        return failWith("mqtt copies over cap");
      MqttCopyPersist q;
      q.priority = static_cast<int>(a);
      q.topic = s1;
      for (std::size_t i = 0; i < f[3].size(); i += 2) {
        uint64_t byte = 0;
        if (!parseHex(f[3].substr(i, 2), 2, byte))
          return failWith("bad mqtt copy hex");
        q.data.push_back(static_cast<uint8_t>(byte));
      }
      st.mqtt_copies.push_back(std::move(q));
    } else if (tag == "Y") {
      // Y <age_sec> <epoch> <task>
      if (seen_wdt || f.size() != 4 ||
          !parseInt(f[1], 0, INT64_MAX, a) ||
          !parseInt(f[2], INT64_MIN, INT64_MAX, b) ||
          !unescapeField(f[3], s1) || s1.empty() ||
          !validString(s1, kMaxShortBytes))
        return failWith("bad wdt stale line");
      seen_wdt = true;
      st.wdt_stale_age_sec = a;
      st.wdt_stale_epoch = b;
      st.wdt_stale_task = s1;
    } else if (tag == "X") {
      // X <slot> <epoch>
      if (seen_sched || f.size() != 3 || !unescapeField(f[1], s1) ||
          s1.empty() || !validString(s1, kMaxSlotBytes) ||
          !parseInt(f[2], INT64_MIN, INT64_MAX, a))
        return failWith("bad scheduled line");
      seen_sched = true;
      st.scheduled_test_last_slot = s1;
      st.scheduled_test_last_epoch = a;
    } else {
      return failWith("unknown tag");
    }
  }
  if (!seen_saved) return failWith("missing saved line");
  for (const auto& h : st.held_messages)
    if (h.lines.empty()) return failWith("held message has no lines");

  // Processed ring: duplicates keep the newest position, then
  // keep the newest kProcessedCap (serialize never writes more,
  // but a hand-built file is normalised rather than rejected).
  {
    ProcessedHashRing ring;
    ring.load(processed_raw);
    st.processed_hashes = ring.hashes();
  }
  r.ok = true;
  r.error = false;
  r.state = std::move(st);
  return r;
}

// ---- startup seeding ----------------------------------------------------
// 120 s suppression window on a monotonic millisecond clock
// (Arduino millis()).  Wrap-safe for the 32-bit millis() rollover
// as long as it is polled at least once per rollover period,
// which a 120 s window guarantees in practice.
class StartupSuppression {
 public:
  explicit StartupSuppression(uint32_t duration_ms = kStartupSuppressMs)
      : duration_ms_(duration_ms) {}
  // Runtime config (STARTUP_SUPPRESS_SEC); applies to the current
  // window's remaining time as well as future begin() calls.
  void setDurationMs(uint32_t duration_ms) { duration_ms_ = duration_ms; }
  uint32_t durationMs() const { return duration_ms_; }
  void begin(uint32_t now_ms) {
    start_ms_ = now_ms;
    started_ = true;
  }
  bool started() const { return started_; }
  uint32_t elapsedMs(uint32_t now_ms) const {
    if (!started_) return 0;
    return static_cast<uint32_t>(now_ms - start_ms_);
  }
  // True while broadcasts must be held.  Before begin() it is
  // also true: nothing sends until startup seeding has run.
  bool suppressed(uint32_t now_ms) const {
    if (!started_) return true;
    return elapsedMs(now_ms) < duration_ms_;
  }
  uint32_t remainingMs(uint32_t now_ms) const {
    if (!started_) return duration_ms_;
    uint32_t e = elapsedMs(now_ms);
    return e >= duration_ms_ ? 0 : duration_ms_ - e;
  }

 private:
  uint32_t duration_ms_;
  uint32_t start_ms_ = 0;
  bool started_ = false;
};

// Prime a first-fetch state as already sent, in place: volcano
// and river sent snapshots take the current level (valid only in
// the sendable band, matching VolcanoTracker::seed level >= 2
// and RiverTracker::seed level >= 3), weather kinds are sorted
// (the section is already the sent snapshot), typhoon summary
// hashes and tsunami areas stand as sent.  Memorial, scheduled
// and processed sections are untouched: they record real sends.
inline void primeAsSent(PersistedState& st) {
  for (auto& a : st.weather_sent) {
    std::sort(a.kind_codes.begin(), a.kind_codes.end());
    a.kind_codes.erase(
        std::unique(a.kind_codes.begin(), a.kind_codes.end()),
        a.kind_codes.end());
  }
  for (auto& v : st.volcanoes) {
    v.sent_level = v.level;
    v.sent_valid = v.level >= 2;
    v.sent_condition = v.condition;
    v.sent_warning_type_jp = v.warning_type_jp;
  }
  for (auto& r : st.rivers) {
    r.sent_level = r.level;
    r.sent_valid = r.level >= 3;
  }
}

// First-fetch state -> seeded state (copy).  The result produces
// no sendable diff against the same fetch; a later upgrade does
// (see the diff helpers below and the host test).
inline PersistedState seedFromFirstFetch(PersistedState first_fetch) {
  primeAsSent(first_fetch);
  return first_fetch;
}

// Sendable-diff helpers over PersistedState, for callers that
// compare a fresh fetch against the seeded/persisted snapshot
// without going through a tracker.  Tracker users get the same
// decisions from apply()/collectSendable() after seed().
//
// Areas whose current warning-kind set differs from the sent
// snapshot and is non-empty.  An area that cleared entirely is
// not listed (the lifted path reports it, as in Python).
inline std::vector<uint32_t> weatherChangedAreas(
    const PersistedState& sent,
    const std::vector<WeatherSentArea>& current_warning) {
  std::vector<uint32_t> out;
  for (const WeatherSentArea& cur : current_warning) {
    if (cur.kind_codes.empty()) continue;
    std::vector<int> cur_kinds = cur.kind_codes;
    std::sort(cur_kinds.begin(), cur_kinds.end());
    cur_kinds.erase(std::unique(cur_kinds.begin(), cur_kinds.end()),
                    cur_kinds.end());
    const WeatherSentArea* old = nullptr;
    for (const auto& w : sent.weather_sent)
      if (w.area_code == cur.area_code) old = &w;
    if (!old) {
      out.push_back(cur.area_code);
      continue;
    }
    std::vector<int> old_kinds = old->kind_codes;
    std::sort(old_kinds.begin(), old_kinds.end());
    if (old_kinds != cur_kinds) out.push_back(cur.area_code);
  }
  return out;
}

// True when a volcano report at `level` with `condition` would
// send against the seeded/persisted state: level >= 2 and not a
// repeat of the sent snapshot.  A lift from >= 2 (level <= 1
// after a valid sent snapshot) also sends, as a lifted notice.
inline bool volcanoWouldSend(const PersistedState& st,
                             const std::string& name_jp, int level,
                             const std::string& condition) {
  const VolcanoPersist* v = nullptr;
  for (const auto& x : st.volcanoes)
    if (x.name_jp == name_jp) v = &x;
  if (level <= 1) return v && v->sent_valid && v->sent_level >= 2;
  if (!v || !v->sent_valid) return true;
  return v->sent_level != level || v->sent_condition != condition;
}

inline bool riverWouldSend(const PersistedState& st,
                           const std::string& name_jp,
                           const std::string& river_code, int level) {
  const RiverPersist* r = nullptr;
  for (const auto& x : st.rivers)
    if (x.name_jp == name_jp && x.river_code == river_code) r = &x;
  if (level < 3) return r && r->sent_valid && r->sent_level >= 3;
  if (!r || !r->sent_valid) return true;
  return r->sent_level != level;
}

// ---- tracker seeding wrappers (templates, no net headers) -------------
// Each wrapper calls the tracker's own seed(), which records the
// state and marks it already sent; nothing is broadcast.  The
// caller runs these on the first fetch after startup, inside the
// StartupSuppression window, then uses apply() for later fetches.

// WeatherStateTable::seedWithoutSend(observations, now).
template <typename Table, typename Observations>
inline void seedWeatherFirstFetch(Table& table,
                                  const Observations& observations,
                                  int64_t now_epoch) {
  table.seedWithoutSend(observations, now_epoch);
}

// VolcanoTracker::seed per parsed VFVO50.  Returns how many
// volcanoes at level >= 2 were retained: they stay in
// tracker.snapshots() for DM replies but produce no broadcast,
// and a repeat apply() of the same report sends nothing, while
// an upgrade does.
template <typename Tracker, typename ParsedRange>
inline std::size_t seedVolcanoFirstFetch(Tracker& tracker,
                                         const ParsedRange& parsed_list,
                                         int64_t now_epoch) {
  std::size_t retained_ge2 = 0;
  for (const auto& parsed : parsed_list) {
    tracker.seed(parsed, now_epoch);
    if (parsed.level >= 2) ++retained_ge2;
  }
  return retained_ge2;
}

// RiverTracker::seed per parsed VXKO (Python first pass is state
// reconstruction only).  Returns count retained at level >= 3.
template <typename Tracker, typename ParsedRange>
inline std::size_t seedRiverFirstFetch(Tracker& tracker,
                                       const ParsedRange& parsed_list,
                                       int64_t now_epoch) {
  std::size_t retained_ge3 = 0;
  for (const auto& parsed : parsed_list) {
    tracker.seed(parsed, now_epoch);
    if (parsed.level >= 3 && !parsed.lifted_code) ++retained_ge3;
  }
  return retained_ge3;
}

// TyphoonTracker::seed(batch): summary fingerprints recorded as
// sent, so the same batch applied later sends nothing.
template <typename Tracker, typename Batch>
inline void seedTyphoonFirstFetch(Tracker& tracker, const Batch& batch,
                                  int64_t now_epoch) {
  tracker.seed(batch, now_epoch);
}

// TsunamiTracker::seed(parsed): active grade map recorded
// without sending.  Returns true when an active map was seeded.
// Note: seed() sets the issue epoch to now_epoch, which restarts
// the 90 s / 300 s cancellation suppression from startup; the
// persisted issue_epoch cannot be restored through the current
// tracker API (see README.md).
template <typename Tracker, typename Parsed>
inline bool seedTsunamiFirstFetch(Tracker& tracker, const Parsed& parsed,
                                  int64_t now_epoch) {
  tracker.seed(parsed, now_epoch);
  return tracker.active();
}

}  // namespace state_store
}  // namespace jpeq_lite

// ---- LittleFS glue (Arduino only) ---------------------------------------
#ifdef ARDUINO
#include <LittleFS.h>

namespace jpeq_lite {
namespace state_store {

inline constexpr const char* kDefaultStatePath = "/state/state_store.txt";

// Load and deserialize.  A missing file is not an error
// (first boot): ok=false, error=false, empty state.  A present
// but corrupt file: ok=false, error=true, empty state.
inline DeserializeResult loadFromLittleFs(
    const char* path = kDefaultStatePath) {
  DeserializeResult r;
  File f = LittleFS.open(path, "r");
  if (!f) {
    r.ok = false;
    r.error = false;
    r.error_message = "not found";
    return r;
  }
  std::string text;
  // Bounded read: one byte past the cap is enough to reject.
  while (f.available() && text.size() <= kMaxSerializedBytes)
    text += static_cast<char>(f.read());
  f.close();
  return deserialize(text);
}

// Serialize and write via a temp file + rename, so a power loss
// mid-write leaves the previous file (or a stray .tmp) rather
// than a torn state file.  LittleFS rename does not replace an
// existing destination on ESP32, so the old file is removed
// first; the window between remove and rename is the one place
// a power loss loses the state, which then falls back to
// first-fetch seeding.  Returns false without touching the
// existing file when serialization itself fails.
inline bool saveToLittleFs(const PersistedState& st,
                           const char* path = kDefaultStatePath) {
  SerializeResult ser = serialize(st);
  if (!ser.ok) return false;
  std::string tmp = std::string(path) + ".tmp";
  // Parent directory: "/state/..." -> mkdir("/state"), matching
  // the sketch's dm_save_state() convention.
  std::string p(path);
  std::size_t slash = p.rfind('/');
  if (slash != std::string::npos && slash > 0)
    LittleFS.mkdir(p.substr(0, slash).c_str());
  File f = LittleFS.open(tmp.c_str(), "w");
  if (!f) return false;
  std::size_t written = f.write(
      reinterpret_cast<const uint8_t*>(ser.text.data()), ser.text.size());
  f.close();
  if (written != ser.text.size()) {
    LittleFS.remove(tmp.c_str());
    return false;
  }
  LittleFS.remove(path);
  return LittleFS.rename(tmp.c_str(), path);
}

}  // namespace state_store
}  // namespace jpeq_lite
#endif  // ARDUINO

// dm_query.h -- DM query commands, behavioural parity with Python
// JPEQ (jpeq_tx_yakitama_39.py lines 2316-2633, 6961-7090; v4.0
// candidate keeps the same forms).  Portable C++17, no Arduino.
//
// Commands (DM in -> DM out only, whole-message match,
// case-insensitive): #EQ[n] [I<intensity>] [M<mag>] [place],
// #TSU[n] [place], #WX [L<level>] [place] (omitted level = L3+,
// #MW [place] (marine, Lite addition 2026-12-17),
// 2026-12-07 decision), #TY, #FLD [place], #VOL [place].
// #EQ/#TSU are history; the rest are current state only.
// Non-matching DM text is ignored silently (Python returns None).
// Exactly one reply set is produced even when empty, with the
// conditions echoed in the empty form.  Reply priority is 90
// (priority::kDm); the caller enqueues each line as its own DM.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace jpeq_lite {

enum class DmCmd { kEq, kTsu, kWx, kTy, kFld, kVol, kMw };

struct DmCommand {
  DmCmd cmd = DmCmd::kEq;
  int count = 5;                    // #EQ/#TSU (1..10, default 5)
  int min_scale = 30;               // #EQ internal scale (30 = I3)
  std::string intensity_label;      // as typed ("5-"), empty if omitted
  std::optional<double> min_mag;    // #EQ
  int level = 3;                    // #WX (default L3+)
  std::string place;                // remaining tokens, single-spaced
};

// nullopt = not a command (ignore, no reply), exactly as Python
// parse_dm_command returning None.
std::optional<DmCommand> parseDmCommand(const std::string& text);

// Maintenance relay command (2026-12-17, YNGMT): DM starting with
// #msg (case-insensitive, word boundary: end or whitespace after)
// followed by arbitrary text.  Returns the body text (trimmed,
// may be empty for a bare #msg); nullopt = not a #msg command
// (#msgx, plain text, other #commands).  Relay form is one line,
// as in Python JPEQ's ensure_custom_prefix (corrected 2026-12-17,
// YNGMT: no date title line, no [JPEQ] body line):
//   [[JPEQ]] <body>
// A body already starting with a [[...]] or [...] prefix is kept
// as-is, exactly as Python does.
std::optional<std::string> parseMsgCommand(const std::string& text);
std::vector<std::string> buildMaintenanceLines(const std::string& body);
// Sender allowlist for #msg: comma-separated node ids in
// Meshtastic form "!aabbccdd" (the ! is optional, hex case
// insensitive).  Empty list = nobody may relay (fail closed).
bool msgSenderAllowed(uint32_t sender, const std::string& allowlist);

// Python dm_place_match: substring, case-insensitive; a leading
// "Off " restricts to offshore names ("Off ..." epicentres).
bool dmPlaceMatch(const std::string& place, const std::string& name_en);

// ---- reply input snapshots (English already resolved by caller) ------
struct DmEqEvent {
  std::string time;           // "YYYY/MM/DD HH:MM" display form
  std::string epicenter_en;
  bool has_name = true;       // Python skips empty hypocenter name
  bool mag_valid = true;      // Python skips magnitude ""/"-"/None
  double magnitude = 0.0;     // negative treated as unknown ("M:-")
  int max_scale = 0;          // internal scale 10..70
  int code = 0;               // 554 events are skipped (Python)
};
struct DmWxKind {
  std::string code;   // 2-digit kind code (sort key)
  int lv = 1;
  std::string en;
  std::string since;  // "HH:MM", may be empty
};
struct DmWxArea {
  std::string area_en;
  std::vector<DmWxKind> kinds;
};
struct DmTsuEntry {
  std::string time;
  std::vector<std::string> lines;  // broadcast-form lines
};
struct DmTyphoon {
  std::string number;
  std::string name;
  std::string summary;  // broadcast summary; compacted for DM
};
struct DmRiver {
  std::string river_en;
  std::string pref;
  int level = 0;
  std::string issued_time;  // "HH:MM", may be empty
};
struct DmVolcano {
  std::string volcano_en;
  int level = 1;
};
struct DmMarine {
  std::string prefix;  // "[MW] <Lv.3> Storm" (broadcast form)
  std::string area_en;
};

struct DmState {
  std::vector<DmEqEvent> eq_history;    // newest first
  std::vector<DmTsuEntry> tsu_history;  // newest first
  std::vector<DmWxArea> wx_areas;
  std::vector<DmTyphoon> typhoons;      // active only, number order
  std::vector<DmRiver> rivers;          // level desc, name asc
  std::vector<DmVolcano> volcanoes;     // level >= 2, level desc
  std::vector<DmMarine> marine;         // active only, code 0 excluded
};

// Build reply lines exactly as Python build_*_reply_lines.
// now_str is JST "YYYY/MM/DD HH:MM".
std::vector<std::string> buildDmReplyLines(const DmCommand& cmd,
                                           const DmState& state,
                                           const std::string& now_str);

// ---- acceptance gate: dedup + cooldown (Python _dm_handle_command) ---
// Duplicate (sender, packet_id) within 1 h / 512 entries: dropped.
// Same sender within 60 s of the last accepted command: dropped.
// Both drops are silent (log only in Python).  packet_id 0 means
// "no id" and skips dedup, as in Python (`if packet_id:`).
class DmGate {
 public:
  enum class Decision { kAccept, kDuplicate, kCooldown };
  Decision check(uint32_t sender, uint32_t packet_id, double now_sec);
  std::size_t seenCount() const { return seen_.size(); }

 private:
  struct Seen { uint32_t sender; uint32_t packet_id; double at; };
  struct Last { uint32_t sender; double at; };
  std::vector<Seen> seen_;   // insertion order, cap 512
  std::vector<Last> last_;   // per sender, bounded by pruning
};

// ---- persistent history stores ---------------------------------------
// Python: EQ history store cap 250 (data/eq_history.json), tsunami
// broadcast history cap 50 (data/tsunami_broadcast_history.json),
// recorded at broadcast time, surviving restart.  Lite keeps the
// same caps and serialises to a line format for LittleFS; the
// sketch owns the file I/O.  Format (tab-separated, \t \n \\ escaped):
//   EQ\t<time>\t<epicenter_en>\t<mag or ->\t<max_scale>\t<code>
//   TSU\t<time>\t<line1>\t<line2>...
// Newest first in memory; serialised oldest first (append order).
class DmHistoryStore {
 public:
  void addEq(DmEqEvent ev);        // dedup by time|epicenter (newest wins)
  void addTsu(DmTsuEntry entry);   // broadcast-time record, cap 50
  const std::vector<DmEqEvent>& eq() const { return eq_; }
  const std::vector<DmTsuEntry>& tsu() const { return tsu_; }
  std::string serialize() const;
  void deserialize(const std::string& text);  // bad lines skipped
  void clear() { eq_.clear(); tsu_.clear(); }

 private:
  std::vector<DmEqEvent> eq_;    // newest first, cap 250
  std::vector<DmTsuEntry> tsu_;  // newest first, cap 50
};

}  // namespace jpeq_lite

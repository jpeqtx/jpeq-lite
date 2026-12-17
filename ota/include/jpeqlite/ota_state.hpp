// OTA bookkeeping persisted across reboots (LittleFS /ota_state.json
// on device).  Portable C++17, header-only; the sketch owns the file
// I/O.  Three facts are kept:
//   - staged_version: an image already written to the inactive slot
//     and hash-verified, waiting for the quiet-condition apply.
//     The boot partition is only switched at apply time, so a
//     reboot before apply keeps running the old image and the
//     staged image can still be applied afterwards.
//   - failed_version + failed_epoch: the last version whose health
//     gate rolled back.  The same version is not re-applied for
//     24 h (design doc section 6: without this, a manifest that
//     keeps offering the bad version ping-pongs the unit).  A
//     manual forced check bypasses the suppression.
//   - applied_version: last version confirmed healthy, for status.
// Config, state and dictionary files are never touched by OTA;
// this file is OTA's own.
#pragma once
#include <cstdint>
#include <string>

#include "jpeqlite/manifest.hpp"

namespace jpeqlite {

struct OtaState {
  std::string staged_version;   // "" = nothing staged
  std::string failed_version;   // "" = no recorded rollback
  int64_t failed_epoch = 0;     // seconds; 0 = clock was unsynced
  std::string applied_version;  // last health-confirmed version
};

inline std::string ota_state_to_json(const OtaState& s) {
  std::string out = "{\"staged_version\":\"";
  out += s.staged_version;
  out += "\",\"failed_version\":\"";
  out += s.failed_version;
  out += "\",\"failed_epoch\":";
  out += std::to_string(s.failed_epoch);
  out += ",\"applied_version\":\"";
  out += s.applied_version;
  out += "\"}\n";
  return out;
}

namespace ota_state_detail {
// Extract "key":"value" with a plain scan.  Values we write are
// version strings (digits and dots), so no escape handling is
// needed; anything unexpected yields "" rather than a guess.
inline std::string string_field(const std::string& json,
                                const char* key) {
  std::string needle = "\"";
  needle += key;
  needle += "\":\"";
  size_t at = json.find(needle);
  if (at == std::string::npos) return "";
  size_t begin = at + needle.size();
  size_t end = json.find('"', begin);
  if (end == std::string::npos) return "";
  std::string value = json.substr(begin, end - begin);
  Version v;
  if (!value.empty() && !parse_version(value, v)) return "";
  return value;
}
inline int64_t int_field(const std::string& json, const char* key) {
  std::string needle = "\"";
  needle += key;
  needle += "\":";
  size_t at = json.find(needle);
  if (at == std::string::npos) return 0;
  size_t begin = at + needle.size();
  size_t i = begin;
  if (i < json.size() && json[i] == '-') ++i;
  bool any = false;
  int64_t value = 0;
  for (; i < json.size() && json[i] >= '0' && json[i] <= '9'; ++i) {
    value = value * 10 + (json[i] - '0');
    any = true;
  }
  if (!any) return 0;
  return json[begin] == '-' ? -value : value;
}
}  // namespace ota_state_detail

inline OtaState ota_state_from_json(const std::string& json) {
  OtaState s;
  s.staged_version = ota_state_detail::string_field(json, "staged_version");
  s.failed_version = ota_state_detail::string_field(json, "failed_version");
  s.failed_epoch = ota_state_detail::int_field(json, "failed_epoch");
  s.applied_version =
      ota_state_detail::string_field(json, "applied_version");
  return s;
}

// True when offering `version_text` again would repeat a rollback
// that happened within the suppression window.  If either clock
// reading is unsynced (before 2020-01-01), suppress without a
// time bound: re-applying a known-bad image on a guess about the
// time is worse than waiting for an operator's forced check.
inline bool ota_version_suppressed(const OtaState& s,
                                   const std::string& version_text,
                                   int64_t now_epoch,
                                   int64_t window_sec = 86400) {
  if (s.failed_version.empty() || s.failed_version != version_text)
    return false;
  const int64_t kSyncedFloor = 1577836800;  // 2020-01-01 UTC
  if (s.failed_epoch < kSyncedFloor || now_epoch < kSyncedFloor)
    return true;
  return now_epoch - s.failed_epoch < window_sec;
}

}  // namespace jpeqlite

// runtime_config.hpp -- runtime behaviour settings for JPEQ Lite.
//
// Python parity: these are the Config keys of jpeq_tx_yakitama_39.py
// that Lite actually implements, externalised from compile-time
// constants into /config.json on LittleFS (Python: data/config.json
// via Config.load_defaults).  Defaults are exactly the behaviour
// Lite had before this file existed; where that differs from the
// Python default it is noted per key (STARTUP_SUPPRESS_SEC: the
// Python send path uses 120 s, not Config's 60; LOG_MAX_FILE_SIZE:
// 64 KiB per generation on Lite's 3.625 MiB LittleFS, not 10 MiB;
// ENABLE_TYPHOON_MAP_URL: default ON since 2026-12-17 (Python
// parity; Lite previously did not send the typhoon map URL).
//
// Secrets never live here: WiFi credentials stay in wifi_config.h,
// MQTT/Discord/SMTP endpoints and credentials stay in
// send_config.h.  Keys that look like secrets are rejected by name.
//
// Validation: an invalid value (wrong type, out of range, unknown
// enum) is rejected and the previous/default value is kept; the
// rejection is reported in ParseResult::errors.  Unknown keys are
// reported and ignored (Python ignores them silently; Lite says so
// on serial so a typo is visible).  A malformed file as a whole
// yields all defaults.  The struct is plain old data so the sketch
// can snapshot it under a mutex on the EEW path with no allocation.
//
// Portable C++17, header-only; LittleFS glue at the bottom is
// compiled only under ARDUINO (same pattern as state_store.hpp).
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

// OTA defaults may be baked in by send_config.h (management-PC
// form, 2026-12-17): the operator's own build sets
// JPEQLITE_OTA_MANIFEST_URL_DEFAULT /
// JPEQLITE_OTA_AUTO_APPLY_DEFAULT there, so a fresh or migrated
// config checks the management PC without a serial session.
// Repository builds leave both unset: OTA disabled, manual apply.
#ifndef JPEQLITE_OTA_MANIFEST_URL_DEFAULT
#define JPEQLITE_OTA_MANIFEST_URL_DEFAULT ""
#endif
#ifndef JPEQLITE_OTA_AUTO_APPLY_DEFAULT
#define JPEQLITE_OTA_AUTO_APPLY_DEFAULT 0
#endif

namespace jpeq_lite {
namespace runtime_config {

enum class EewSendMode : uint8_t { kAll, kFirstCancel };
enum class EewMapUrlMode : uint8_t { kNone, kFirst, kAll };

struct RuntimeConfig {
  // Outlets (Python USE_LORA / USE_MQTT / ENABLE_DISCORD).  The
  // endpoints/credentials themselves stay in send_config.h; these
  // only enable/disable an already-configured outlet.
  bool use_lora = true;
  bool use_mqtt = true;
  bool enable_discord = true;
  // Categories (Python ENABLE_*).  Disabling a category stops its
  // sends; fetching, state tracking and DM history continue, as in
  // Python where the send function is what checks the flag.  The
  // satellite equivalents (Dc1/2/3/4/5/6/8/9/10/11/12, MT44
  // J-ALERT) are gated by the same flags in the pipeline.
  bool enable_eew = true;
  bool enable_eq = true;
  bool enable_tsunami = true;
  bool enable_warning = true;
  bool enable_megaquake = true;
  bool enable_typhoon_info = true;
  bool enable_typhoon_map_url = true;  // Python default (2026-12-17)
  bool enable_volcano = true;
  bool enable_river_flood = true;
  bool enable_jalert = true;
  bool enable_map_url = true;  // EQ map URL (Python ENABLE_MAP_URL)
  bool use_scheduled_test = true;
  // Meshtastic relay (rebroadcast).  No Python Config key: the
  // Python side's node is ordinary Meshtastic firmware and relays
  // by default, so parity is default ON.  Turn off only where this
  // unit must be endpoint-only (see src/send/relay.hpp).
  bool enable_relay = true;
  // OTA.  Empty manifest URL = OTA disabled: no periodic check,
  // no download.  A non-empty URL is an explicit operator
  // instruction to fetch from that host; http is accepted only
  // for that configured host (LAN form), https elsewhere.  The
  // defaults come from send_config.h macros (empty/off in the
  // repository; the management-PC build bakes in its LAN URL and
  // auto-apply, with manifest signing via OTA_SIGN_KEY_HEX).
  // The URL carries no credentials: userinfo is rejected.
  char ota_manifest_url[192] = JPEQLITE_OTA_MANIFEST_URL_DEFAULT;
  bool ota_auto_apply = JPEQLITE_OTA_AUTO_APPLY_DEFAULT != 0;
  // Thresholds / modes.
  // Threshold defaults (2026-12-17, YNGMT): normal earthquake
  // reports from intensity 1, EEW from predicted intensity 3,
  // weather warnings from Lv.3 (advisories not sent), marine
  // warnings all sent (Lv.1 wind, fog, icing, swell included).
  // CONFIG_VERSION 2 migration: a persisted file without the
  // version key predates these defaults, so its threshold keys
  // are ignored once and the defaults take effect; after the
  // next save the file carries version 2 and TFT/serial changes
  // persist normally.  Version 3 (2026-12-17): a pre-version-3
  // file's empty MSG_ALLOWED_NODES is the old unset default, not
  // an operator clearing the list, so the YN_3 default below is
  // kept; a version-3 empty list means nobody (fail closed) and
  // is respected.  A non-empty list is kept at any version.
  // Version 4 (2026-12-17): a pre-version-4 file's empty
  // OTA_MANIFEST_URL / false OTA_AUTO_APPLY are the old unset
  // defaults, not an operator disabling OTA, so the send_config.h
  // defaults are kept; version-4 values are respected as set.
  int config_version = 5;     // CONFIG_VERSION
  int min_sendo_scale = 10;   // MIN_SENDO_SCALE (10 = intensity 1)
  int eew_min_scale = 30;     // EEW_MIN_SCALE (30 = intensity 3)
  int weather_min_level = 3;  // WEATHER_MIN_LEVEL (Lv.3 = warning)
  int marine_min_level = 1;   // MARINE_MIN_LEVEL (1 = send all)
  bool enable_marine = true;      // ENABLE_MARINE
  bool enable_satellite = true;   // ENABLE_SATELLITE
  int display_brightness = 100;   // DISPLAY_BRIGHTNESS (percent)
  int display_auto_off_sec = 0;   // DISPLAY_AUTO_OFF_SEC (0 = never)
  EewSendMode eew_send_mode = EewSendMode::kAll;
  EewMapUrlMode eew_map_url_mode = EewMapUrlMode::kFirst;
  // Intervals (seconds).
  int jma_fetch_interval_sec = 60;        // JMA_FETCH_INTERVAL_SEC
  int tsunami_fallback_interval_sec = 120;  // TSUNAMI_FALLBACK_...
  int ws_backoff_init_sec = 3;            // WS_BACKOFF_INIT
  int ws_backoff_max_sec = 30;            // WS_BACKOFF_MAX
  int startup_suppress_sec = 120;  // actual Python send-path value
  int warning_stale_hours = 6;     // WARNING_STALE_HOURS
  int duplicate_suppress_sec = 15;  // DUPLICATE_SUPPRESS_SEC
  int history_fetch_limit_eq = 100;   // HISTORY_FETCH_LIMIT_EQ
  int history_fetch_limit_ts = 100;   // HISTORY_FETCH_LIMIT_TS
  // Per-generation log cap on LittleFS (2 generations kept).
  int log_max_file_size = 65536;
  // TX pacing between messages: normal 8 s (2026-12-14,
  // YNGMT: under 12 s with no drops; 8 s measured 10/10 TX
  // plus return copies), urgent (EEW/J-ALERT) 3 s.
  // Python form is 24000/15000; set those to restore it.
  int tx_pacing_normal_ms = 8000;  // TX_PACING_NORMAL_MS
  int tx_pacing_urgent_ms = 3000;   // TX_PACING_URGENT_MS
  // [[SCH_TX]] hours JST (SCHEDULED_TEST_HOURS).
  int scheduled_test_hours[8] = {9, 12, 15, 18, 21, 0, 0, 0};
  int scheduled_test_hour_count = 5;
  // #msg maintenance relay allowlist (2026-12-17, YNGMT):
  // comma-separated node ids "!aabbccdd".  Empty = nobody may
  // relay (fail closed).  Node ids are not credentials.
  // Default: YN_3, YNGMT's T1000-E (!1457070d; recorded in
  // ~/memory/topics/meshtastiquest-miyoo.md).  YN_R (YN_Retro)
  // is deliberately NOT listed yet: no node id for it is
  // recorded in the topic files / MEMORY.md, and the daily
  // record says the recorded id and the local config disagree
  // and need real-device confirmation (2026-12-17).  Once
  // confirmed, add it here or via MSG_ALLOWED_NODES in
  // /config.json / serial `cfg set MSG_ALLOWED_NODES
  // !1457070d,!xxxxxxxx` -- do not guess an id.
  char msg_allowed_nodes[160] = "!1457070d";
};

inline RuntimeConfig defaults() { return RuntimeConfig{}; }

inline bool equal(const RuntimeConfig& a, const RuntimeConfig& b) {
  if (a.use_lora != b.use_lora || a.use_mqtt != b.use_mqtt ||
      a.enable_discord != b.enable_discord ||
      a.enable_eew != b.enable_eew || a.enable_eq != b.enable_eq ||
      a.enable_tsunami != b.enable_tsunami ||
      a.enable_warning != b.enable_warning ||
      a.enable_megaquake != b.enable_megaquake ||
      a.enable_typhoon_info != b.enable_typhoon_info ||
      a.enable_typhoon_map_url != b.enable_typhoon_map_url ||
      a.enable_volcano != b.enable_volcano ||
      a.enable_river_flood != b.enable_river_flood ||
      a.enable_jalert != b.enable_jalert ||
      a.enable_map_url != b.enable_map_url ||
      a.use_scheduled_test != b.use_scheduled_test ||
      a.enable_relay != b.enable_relay ||
      a.ota_auto_apply != b.ota_auto_apply ||
      std::strcmp(a.ota_manifest_url, b.ota_manifest_url) != 0 ||
      std::strcmp(a.msg_allowed_nodes, b.msg_allowed_nodes) != 0 ||
      a.config_version != b.config_version ||
      a.min_sendo_scale != b.min_sendo_scale ||
      a.eew_min_scale != b.eew_min_scale ||
      a.weather_min_level != b.weather_min_level ||
      a.marine_min_level != b.marine_min_level ||
      a.enable_marine != b.enable_marine ||
      a.enable_satellite != b.enable_satellite ||
      a.display_brightness != b.display_brightness ||
      a.display_auto_off_sec != b.display_auto_off_sec ||
      a.eew_send_mode != b.eew_send_mode ||
      a.eew_map_url_mode != b.eew_map_url_mode ||
      a.jma_fetch_interval_sec != b.jma_fetch_interval_sec ||
      a.tsunami_fallback_interval_sec !=
          b.tsunami_fallback_interval_sec ||
      a.ws_backoff_init_sec != b.ws_backoff_init_sec ||
      a.ws_backoff_max_sec != b.ws_backoff_max_sec ||
      a.startup_suppress_sec != b.startup_suppress_sec ||
      a.warning_stale_hours != b.warning_stale_hours ||
      a.duplicate_suppress_sec != b.duplicate_suppress_sec ||
      a.history_fetch_limit_eq != b.history_fetch_limit_eq ||
      a.history_fetch_limit_ts != b.history_fetch_limit_ts ||
      a.log_max_file_size != b.log_max_file_size ||
      a.tx_pacing_normal_ms != b.tx_pacing_normal_ms ||
      a.tx_pacing_urgent_ms != b.tx_pacing_urgent_ms ||
      a.scheduled_test_hour_count != b.scheduled_test_hour_count)
    return false;
  for (int i = 0; i < a.scheduled_test_hour_count; ++i)
    if (a.scheduled_test_hours[i] != b.scheduled_test_hours[i])
      return false;
  return true;
}

inline const char* eewSendModeName(EewSendMode m) {
  return m == EewSendMode::kFirstCancel ? "first_cancel" : "all";
}
inline const char* eewMapUrlModeName(EewMapUrlMode m) {
  switch (m) {
    case EewMapUrlMode::kNone: return "none";
    case EewMapUrlMode::kAll: return "all";
    default: return "first";
  }
}

// ---- key table ---------------------------------------------------------
enum class KeyKind : uint8_t { kBool, kInt, kEnum, kHours, kString };
struct KeySpec {
  const char* name;  // Python Config key name
  KeyKind kind;
  int min_value;  // kInt range (inclusive)
  int max_value;
};
inline const KeySpec* keySpecs(std::size_t& count) {
  static const KeySpec kSpecs[] = {
      {"USE_LORA", KeyKind::kBool, 0, 0},
      {"USE_MQTT", KeyKind::kBool, 0, 0},
      {"ENABLE_DISCORD", KeyKind::kBool, 0, 0},
      {"ENABLE_EEW", KeyKind::kBool, 0, 0},
      {"ENABLE_EQ", KeyKind::kBool, 0, 0},
      {"ENABLE_TSUNAMI", KeyKind::kBool, 0, 0},
      {"ENABLE_WARNING", KeyKind::kBool, 0, 0},
      {"ENABLE_MEGAQUAKE", KeyKind::kBool, 0, 0},
      {"ENABLE_TYPHOON_INFO", KeyKind::kBool, 0, 0},
      {"ENABLE_TYPHOON_MAP_URL", KeyKind::kBool, 0, 0},
      {"ENABLE_VOLCANO", KeyKind::kBool, 0, 0},
      {"ENABLE_RIVER_FLOOD", KeyKind::kBool, 0, 0},
      {"ENABLE_JALERT", KeyKind::kBool, 0, 0},
      {"ENABLE_MAP_URL", KeyKind::kBool, 0, 0},
      {"USE_SCHEDULED_TEST", KeyKind::kBool, 0, 0},
      // Intensity scales are the internal 10..70 steps; any value in
      // range is a usable threshold (Python compares >=).
      {"CONFIG_VERSION", KeyKind::kInt, 0, 99},
      {"MIN_SENDO_SCALE", KeyKind::kInt, 0, 70},
      {"EEW_MIN_SCALE", KeyKind::kInt, 0, 70},
      {"WEATHER_MIN_LEVEL", KeyKind::kInt, 1, 5},
      {"MARINE_MIN_LEVEL", KeyKind::kInt, 1, 4},
      {"ENABLE_MARINE", KeyKind::kBool, 0, 0},
      {"ENABLE_SATELLITE", KeyKind::kBool, 0, 0},
      {"DISPLAY_BRIGHTNESS", KeyKind::kInt, 10, 100},
      {"DISPLAY_AUTO_OFF_SEC", KeyKind::kInt, 0, 3600},
      {"EEW_SEND_MODE", KeyKind::kEnum, 0, 0},
      {"EEW_MAP_URL_MODE", KeyKind::kEnum, 0, 0},
      {"JMA_FETCH_INTERVAL_SEC", KeyKind::kInt, 10, 3600},
      {"TSUNAMI_FALLBACK_INTERVAL_SEC", KeyKind::kInt, 10, 3600},
      {"WS_BACKOFF_INIT", KeyKind::kInt, 1, 300},
      {"WS_BACKOFF_MAX", KeyKind::kInt, 1, 3600},
      {"STARTUP_SUPPRESS_SEC", KeyKind::kInt, 0, 3600},
      {"WARNING_STALE_HOURS", KeyKind::kInt, 1, 168},
      {"DUPLICATE_SUPPRESS_SEC", KeyKind::kInt, 0, 3600},
      {"HISTORY_FETCH_LIMIT_EQ", KeyKind::kInt, 1, 250},
      {"HISTORY_FETCH_LIMIT_TS", KeyKind::kInt, 1, 250},
      // LittleFS budget: 2 generations, so at most 256 KiB total.
      {"LOG_MAX_FILE_SIZE", KeyKind::kInt, 4096, 131072},
      {"TX_PACING_NORMAL_MS", KeyKind::kInt, 0, 120000},
      {"TX_PACING_URGENT_MS", KeyKind::kInt, 0, 120000},
      {"SCHEDULED_TEST_HOURS", KeyKind::kHours, 0, 23},
      {"ENABLE_RELAY", KeyKind::kBool, 0, 0},
      {"OTA_AUTO_APPLY", KeyKind::kBool, 0, 0},
      {"OTA_MANIFEST_URL", KeyKind::kString, 0, 0},
      {"MSG_ALLOWED_NODES", KeyKind::kString, 0, 0},
  };
  count = sizeof(kSpecs) / sizeof(kSpecs[0]);
  return kSpecs;
}
inline const KeySpec* findKey(const std::string& name) {
  std::size_t n = 0;
  const KeySpec* specs = keySpecs(n);
  for (std::size_t i = 0; i < n; ++i)
    if (name == specs[i].name) return &specs[i];
  return nullptr;
}
// Names that must never be set from runtime config: they belong in
// wifi_config.h / send_config.h on the device only.
inline bool looksLikeSecretKey(const std::string& name) {
  static const char* kNeedles[] = {"PASS", "PASSWORD", "SECRET",
                                   "TOKEN", "WEBHOOK", "SSID",
                                   "CREDENTIAL", "PRIVATE"};
  for (const char* needle : kNeedles)
    if (name.find(needle) != std::string::npos) return true;
  return name == "WIFI_PASS" || name == "ALERT_SMTP_USER" ||
         name == "JPEQ_MQTT_USER" || name == "JPEQ_MQTT_HOST" ||
         name == "ALERT_SMTP_HOST" || name == "ALERT_MAIL_TO";
}

inline bool* boolField(RuntimeConfig& c, const std::string& name) {
  if (name == "USE_LORA") return &c.use_lora;
  if (name == "USE_MQTT") return &c.use_mqtt;
  if (name == "ENABLE_DISCORD") return &c.enable_discord;
  if (name == "ENABLE_EEW") return &c.enable_eew;
  if (name == "ENABLE_EQ") return &c.enable_eq;
  if (name == "ENABLE_TSUNAMI") return &c.enable_tsunami;
  if (name == "ENABLE_WARNING") return &c.enable_warning;
  if (name == "ENABLE_MEGAQUAKE") return &c.enable_megaquake;
  if (name == "ENABLE_TYPHOON_INFO") return &c.enable_typhoon_info;
  if (name == "ENABLE_TYPHOON_MAP_URL")
    return &c.enable_typhoon_map_url;
  if (name == "ENABLE_VOLCANO") return &c.enable_volcano;
  if (name == "ENABLE_RIVER_FLOOD") return &c.enable_river_flood;
  if (name == "ENABLE_JALERT") return &c.enable_jalert;
  if (name == "ENABLE_MAP_URL") return &c.enable_map_url;
  if (name == "USE_SCHEDULED_TEST") return &c.use_scheduled_test;
  if (name == "ENABLE_MARINE") return &c.enable_marine;
  if (name == "ENABLE_SATELLITE") return &c.enable_satellite;
  if (name == "ENABLE_RELAY") return &c.enable_relay;
  if (name == "OTA_AUTO_APPLY") return &c.ota_auto_apply;
  return nullptr;
}
inline int* intField(RuntimeConfig& c, const std::string& name) {
  if (name == "CONFIG_VERSION") return &c.config_version;
  if (name == "MIN_SENDO_SCALE") return &c.min_sendo_scale;
  if (name == "EEW_MIN_SCALE") return &c.eew_min_scale;
  if (name == "WEATHER_MIN_LEVEL") return &c.weather_min_level;
  if (name == "MARINE_MIN_LEVEL") return &c.marine_min_level;
  if (name == "DISPLAY_BRIGHTNESS") return &c.display_brightness;
  if (name == "DISPLAY_AUTO_OFF_SEC") return &c.display_auto_off_sec;
  if (name == "JMA_FETCH_INTERVAL_SEC")
    return &c.jma_fetch_interval_sec;
  if (name == "TSUNAMI_FALLBACK_INTERVAL_SEC")
    return &c.tsunami_fallback_interval_sec;
  if (name == "WS_BACKOFF_INIT") return &c.ws_backoff_init_sec;
  if (name == "WS_BACKOFF_MAX") return &c.ws_backoff_max_sec;
  if (name == "STARTUP_SUPPRESS_SEC") return &c.startup_suppress_sec;
  if (name == "WARNING_STALE_HOURS") return &c.warning_stale_hours;
  if (name == "DUPLICATE_SUPPRESS_SEC")
    return &c.duplicate_suppress_sec;
  if (name == "HISTORY_FETCH_LIMIT_EQ")
    return &c.history_fetch_limit_eq;
  if (name == "HISTORY_FETCH_LIMIT_TS")
    return &c.history_fetch_limit_ts;
  if (name == "LOG_MAX_FILE_SIZE") return &c.log_max_file_size;
  if (name == "TX_PACING_NORMAL_MS") return &c.tx_pacing_normal_ms;
  if (name == "TX_PACING_URGENT_MS") return &c.tx_pacing_urgent_ms;
  return nullptr;
}

// OTA manifest URL: empty (disabled) or http(s)://host[:port]/path
// with no userinfo, no whitespace/quotes/backslash.  Length fits
// the fixed field.  This is a locator, not a credential.
inline bool validOtaManifestUrl(const std::string& url) {
  if (url.empty()) return true;
  if (url.size() >= 192) return false;
  size_t pos = 0;
  if (url.compare(0, 8, "https://") == 0) pos = 8;
  else if (url.compare(0, 7, "http://") == 0) pos = 7;
  else return false;
  size_t slash = url.find('/', pos);
  std::string authority = url.substr(
      pos, slash == std::string::npos ? std::string::npos : slash - pos);
  if (authority.empty() || authority.find('@') != std::string::npos)
    return false;
  for (char c : url) {
    unsigned char u = static_cast<unsigned char>(c);
    if (u <= 0x20 || c == '"' || c == '\\' || c == '#') return false;
  }
  return true;
}

// #msg allowlist form: empty (nobody), or comma-separated node
// ids, each "!" + exactly 8 hex digits, spaces allowed around
// tokens/commas.  Strict so a typo is rejected at config time
// instead of silently never matching a sender.
inline bool validMsgAllowedNodes(const std::string& s) {
  std::size_t i = 0;
  auto skipSpaces = [&]() {
    while (i < s.size() && s[i] == ' ') ++i;
  };
  skipSpaces();
  if (i == s.size()) return true;  // empty = nobody
  for (;;) {
    if (i >= s.size() || s[i] != '!') return false;
    ++i;
    if (i + 8 > s.size()) return false;
    for (int k = 0; k < 8; ++k, ++i) {
      char c = s[i];
      bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                 (c >= 'A' && c <= 'F');
      if (!hex) return false;
    }
    skipSpaces();
    if (i == s.size()) return true;
    if (s[i] != ',') return false;
    ++i;
    skipSpaces();
    if (i == s.size()) return false;  // trailing comma
  }
}

// Cross-field rule, checked after any change: backoff max >= init.
inline bool crossFieldOk(const RuntimeConfig& c, std::string* why) {
  if (c.ws_backoff_max_sec < c.ws_backoff_init_sec) {
    if (why) *why = "WS_BACKOFF_MAX < WS_BACKOFF_INIT";
    return false;
  }
  return true;
}

// ---- value parsing (shared by JSON file and serial `cfg set`) ---------
struct Value {
  enum class Type : uint8_t { kBool, kInt, kString, kHours, kInvalid };
  Type type = Type::kInvalid;
  bool b = false;
  long long i = 0;
  std::string s;
  std::vector<int> hours;
};

// Apply one already-parsed value.  On rejection returns false, sets
// *error, and leaves cfg untouched for that key.
// check_cross=false is for whole-file parsing: the cross-field
// rule is then judged on the file's final values, so key order in
// the file cannot reject a consistent pair.
inline bool applyValue(RuntimeConfig& cfg, const std::string& name,
                       const Value& v, std::string* error,
                       bool check_cross = true) {
  auto fail = [&](const std::string& msg) {
    if (error) *error = name + ": " + msg;
    return false;
  };
  if (looksLikeSecretKey(name))
    return fail("secret settings stay in wifi_config.h/send_config.h");
  const KeySpec* spec = findKey(name);
  if (!spec) return fail("unknown key (ignored)");
  RuntimeConfig next = cfg;
  switch (spec->kind) {
    case KeyKind::kBool: {
      if (v.type != Value::Type::kBool) return fail("expected true/false");
      *boolField(next, name) = v.b;
      break;
    }
    case KeyKind::kInt: {
      if (v.type != Value::Type::kInt) return fail("expected integer");
      if (v.i < spec->min_value || v.i > spec->max_value)
        return fail("out of range " + std::to_string(spec->min_value) +
                    ".." + std::to_string(spec->max_value));
      *intField(next, name) = static_cast<int>(v.i);
      break;
    }
    case KeyKind::kEnum: {
      if (v.type != Value::Type::kString) return fail("expected string");
      if (name == "EEW_SEND_MODE") {
        if (v.s == "all") next.eew_send_mode = EewSendMode::kAll;
        else if (v.s == "first_cancel")
          next.eew_send_mode = EewSendMode::kFirstCancel;
        else return fail("expected \"all\" or \"first_cancel\"");
      } else {  // EEW_MAP_URL_MODE
        if (v.s == "none") next.eew_map_url_mode = EewMapUrlMode::kNone;
        else if (v.s == "first")
          next.eew_map_url_mode = EewMapUrlMode::kFirst;
        else if (v.s == "all")
          next.eew_map_url_mode = EewMapUrlMode::kAll;
        else return fail("expected \"none\", \"first\" or \"all\"");
      }
      break;
    }
    case KeyKind::kString: {
      if (v.type != Value::Type::kString) return fail("expected string");
      if (name == "OTA_MANIFEST_URL") {
        if (!validOtaManifestUrl(v.s))
          return fail("expected empty or http(s) URL without userinfo");
        std::strncpy(next.ota_manifest_url, v.s.c_str(),
                     sizeof(next.ota_manifest_url) - 1);
        next.ota_manifest_url[sizeof(next.ota_manifest_url) - 1] = '\0';
      } else if (name == "MSG_ALLOWED_NODES") {
        if (v.s.size() >= sizeof(next.msg_allowed_nodes) ||
            !validMsgAllowedNodes(v.s))
          return fail("expected comma node id list (!aabbccdd,...)");
        std::strncpy(next.msg_allowed_nodes, v.s.c_str(),
                     sizeof(next.msg_allowed_nodes) - 1);
        next.msg_allowed_nodes[sizeof(next.msg_allowed_nodes) - 1] =
            '\0';
      }
      break;
    }
    case KeyKind::kHours: {
      if (v.type != Value::Type::kHours) return fail("expected hour list");
      if (v.hours.empty() || v.hours.size() > 8)
        return fail("expected 1..8 hours");
      for (std::size_t a = 0; a < v.hours.size(); ++a) {
        if (v.hours[a] < 0 || v.hours[a] > 23)
          return fail("hour out of range 0..23");
        for (std::size_t b = a + 1; b < v.hours.size(); ++b)
          if (v.hours[a] == v.hours[b]) return fail("duplicate hour");
      }
      next.scheduled_test_hour_count =
          static_cast<int>(v.hours.size());
      for (std::size_t a = 0; a < v.hours.size(); ++a)
        next.scheduled_test_hours[a] = v.hours[a];
      break;
    }
  }
  std::string why;
  if (check_cross && !crossFieldOk(next, &why)) return fail(why);
  cfg = next;
  return true;
}

// Parse a serial `cfg set KEY value` value token for the key's kind.
inline bool parseSerialValue(const std::string& name,
                             const std::string& token, Value& out,
                             std::string* error) {
  const KeySpec* spec = findKey(name);
  if (!spec) {
    if (error)
      *error = name + (looksLikeSecretKey(name)
                           ? ": secret settings stay in "
                             "wifi_config.h/send_config.h"
                           : ": unknown key (ignored)");
    return false;
  }
  switch (spec->kind) {
    case KeyKind::kBool:
      if (token == "true" || token == "1" || token == "on") {
        out.type = Value::Type::kBool; out.b = true; return true;
      }
      if (token == "false" || token == "0" || token == "off") {
        out.type = Value::Type::kBool; out.b = false; return true;
      }
      if (error) *error = name + ": expected true/false";
      return false;
    case KeyKind::kInt: {
      if (token.empty()) break;
      char* end = nullptr;
      long long v = std::strtoll(token.c_str(), &end, 10);
      if (end && *end == '\0') {
        out.type = Value::Type::kInt; out.i = v; return true;
      }
      if (error) *error = name + ": expected integer";
      return false;
    }
    case KeyKind::kEnum:
    case KeyKind::kString:
      // "-" clears a string key from serial (empty token impossible).
      out.type = Value::Type::kString;
      out.s = (spec->kind == KeyKind::kString && token == "-") ? ""
                                                               : token;
      return true;
    case KeyKind::kHours: {
      // Comma list, e.g. 9,12,15,18,21
      std::size_t pos = 0;
      std::vector<int> hours;
      while (pos <= token.size()) {
        std::size_t comma = token.find(',', pos);
        std::string part = token.substr(
            pos, comma == std::string::npos ? std::string::npos
                                            : comma - pos);
        if (part.empty()) break;
        char* end = nullptr;
        long v = std::strtol(part.c_str(), &end, 10);
        if (!end || *end != '\0') break;
        hours.push_back(static_cast<int>(v));
        if (comma == std::string::npos) {
          out.type = Value::Type::kHours; out.hours = hours;
          return true;
        }
        pos = comma + 1;
      }
      if (error) *error = name + ": expected comma hour list";
      return false;
    }
  }
  if (error) *error = name + ": bad value";
  return false;
}

// Human/serial form of one key's current value.
inline std::string valueString(const RuntimeConfig& c,
                               const std::string& name) {
  const KeySpec* spec = findKey(name);
  if (!spec) return "?";
  RuntimeConfig copy = c;
  switch (spec->kind) {
    case KeyKind::kBool:
      return *boolField(copy, name) ? "true" : "false";
    case KeyKind::kInt:
      return std::to_string(*intField(copy, name));
    case KeyKind::kString:
      if (name == "OTA_MANIFEST_URL")
        return std::string(c.ota_manifest_url);
      if (name == "MSG_ALLOWED_NODES")
        return std::string(c.msg_allowed_nodes);
      return std::string();
    case KeyKind::kEnum:
      return name == "EEW_SEND_MODE"
                 ? eewSendModeName(c.eew_send_mode)
                 : eewMapUrlModeName(c.eew_map_url_mode);
    case KeyKind::kHours: {
      std::string out;
      for (int i = 0; i < c.scheduled_test_hour_count; ++i) {
        if (i) out += ",";
        out += std::to_string(c.scheduled_test_hours[i]);
      }
      return out;
    }
  }
  return "?";
}

// ---- JSON file form ------------------------------------------------------
// Flat object only: string keys, bool/int/string/hour-array values.
// Anything else (nested objects, floats, null) makes the whole file
// malformed -> all defaults, so a damaged file can never half-apply.
struct ParseResult {
  RuntimeConfig config = defaults();
  bool malformed = false;  // whole file rejected, config = defaults
  std::vector<std::string> errors;  // per-key rejections / unknowns
  int applied = 0;                  // keys accepted from the file
};

namespace detail {
struct JsonCursor {
  const char* p;
  const char* end;
  void ws() {
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' ||
                       *p == '\r'))
      ++p;
  }
  bool eat(char c) {
    ws();
    if (p < end && *p == c) { ++p; return true; }
    return false;
  }
  bool parseString(std::string& out) {
    ws();
    if (p >= end || *p != '"') return false;
    ++p;
    out.clear();
    while (p < end && *p != '"') {
      unsigned char c = static_cast<unsigned char>(*p);
      if (c < 0x20) return false;
      if (c == '\\') {
        ++p;
        if (p >= end) return false;
        switch (*p) {
          case '"': out += '"'; break;
          case '\\': out += '\\'; break;
          case '/': out += '/'; break;
          case 'b': out += '\b'; break;
          case 'f': out += '\f'; break;
          case 'n': out += '\n'; break;
          case 'r': out += '\r'; break;
          case 't': out += '\t'; break;
          default: return false;  // \u etc.: not needed, reject file
        }
        ++p;
      } else {
        out += static_cast<char>(c);
        ++p;
      }
      if (out.size() > 256) return false; // OTA_MANIFEST_URL field is 192
    }
    if (p >= end) return false;
    ++p;  // closing quote
    return true;
  }
  bool parseValue(Value& v) {
    ws();
    if (p >= end) return false;
    if (*p == '"') {
      v.type = Value::Type::kString;
      return parseString(v.s);
    }
    if (*p == '[') {
      ++p;
      v.type = Value::Type::kHours;
      v.hours.clear();
      if (eat(']')) return true;
      for (;;) {
        Value item;
        if (!parseValue(item) || item.type != Value::Type::kInt)
          return false;
        if (item.i < -1000 || item.i > 1000) return false;
        v.hours.push_back(static_cast<int>(item.i));
        if (v.hours.size() > 16) return false;
        if (eat(',')) continue;
        return eat(']');
      }
    }
    if (end - p >= 4 && std::strncmp(p, "true", 4) == 0) {
      p += 4; v.type = Value::Type::kBool; v.b = true; return true;
    }
    if (end - p >= 5 && std::strncmp(p, "false", 5) == 0) {
      p += 5; v.type = Value::Type::kBool; v.b = false; return true;
    }
    // Integer only (optional minus, digits).  Floats/exponents make
    // the file malformed rather than silently truncating.
    const char* start = p;
    if (p < end && *p == '-') ++p;
    if (p >= end || *p < '0' || *p > '9') return false;
    while (p < end && *p >= '0' && *p <= '9') ++p;
    if (p < end && (*p == '.' || *p == 'e' || *p == 'E'))
      return false;
    v.type = Value::Type::kInt;
    v.i = std::strtoll(std::string(start, p).c_str(), nullptr, 10);
    return true;
  }
};
}  // namespace detail

inline ParseResult parseJson(const std::string& text) {
  ParseResult r;
  if (text.size() > 8192) {
    r.malformed = true;
    r.errors.push_back("config file too large (>8192 bytes)");
    return r;
  }
  detail::JsonCursor cur{text.data(), text.data() + text.size()};
  RuntimeConfig cfg = defaults();
  std::vector<std::string> seen;
  std::vector<std::pair<std::string, Value>> deferred_thresholds;
  bool version_seen = false;
  bool msg_nodes_seen = false;
  Value msg_nodes_value;
  std::vector<std::pair<std::string, Value>> deferred_ota;
  if (!cur.eat('{')) {
    r.malformed = true;
    r.errors.push_back("config file is not a JSON object");
    return r;
  }
  if (!cur.eat('}')) {
    for (;;) {
      std::string key;
      Value v;
      if (!cur.parseString(key) || !cur.eat(':') ||
          !cur.parseValue(v)) {
        r.malformed = true;
        r.config = defaults();
        r.applied = 0;
        r.errors.push_back("config file malformed; defaults kept");
        return r;
      }
      bool duplicate = false;
      for (const auto& s : seen)
        if (s == key) duplicate = true;
      seen.push_back(key);
      if (duplicate) {
        r.errors.push_back(key + ": duplicate key (ignored)");
      } else if (key == "MIN_SENDO_SCALE" ||
                 key == "EEW_MIN_SCALE" ||
                 key == "WEATHER_MIN_LEVEL" ||
                 key == "MARINE_MIN_LEVEL") {
        // Judged after the whole file: pre-version-2 files keep
        // the 2026-12-17 defaults (see RuntimeConfig comment).
        deferred_thresholds.emplace_back(key, v);
      } else if (key == "MSG_ALLOWED_NODES") {
        // Judged after the whole file (version-3 migration:
        // pre-version-3 empty = old unset default).
        msg_nodes_seen = true;
        msg_nodes_value = v;
      } else if (key == "OTA_MANIFEST_URL" ||
                 key == "OTA_AUTO_APPLY") {
        // Judged after the whole file (version-4 migration:
        // pre-version-4 empty/false = old unset defaults).
        deferred_ota.emplace_back(key, v);
      } else {
        if (key == "CONFIG_VERSION") version_seen = true;
        std::string error;
        if (applyValue(cfg, key, v, &error, false))
          ++r.applied;
        else
          r.errors.push_back(error);
      }
      if (cur.eat(',')) continue;
      if (cur.eat('}')) break;
      r.malformed = true;
      r.config = defaults();
      r.applied = 0;
      r.errors.push_back("config file malformed; defaults kept");
      return r;
    }
  }
  cur.ws();
  if (cur.p != cur.end) {
    r.malformed = true;
    r.config = defaults();
    r.applied = 0;
    r.errors.push_back("trailing data after config object; "
                       "defaults kept");
    return r;
  }
  if (version_seen && cfg.config_version >= 2) {
    for (auto& [key, v] : deferred_thresholds) {
      std::string error;
      if (applyValue(cfg, key, v, &error, false))
        ++r.applied;
      else
        r.errors.push_back(error);
    }
  } else if (!deferred_thresholds.empty()) {
    r.errors.push_back(
        "threshold keys ignored (pre-version-2 config; "
        "2026-12-17 defaults EQ>=1 EEW>=3 WX Lv.3 MW all)");
  }
  if (msg_nodes_seen) {
    bool empty_list = msg_nodes_value.type == Value::Type::kString &&
                      msg_nodes_value.s.find_first_not_of(' ') ==
                          std::string::npos;
    if (empty_list &&
        !(version_seen && cfg.config_version >= 3)) {
      // Pre-version-3 empty was the unset default; keep the
      // YN_3 default instead of locking #msg out again.
      r.errors.push_back(
          "MSG_ALLOWED_NODES empty in pre-version-3 config; "
          "default kept");
    } else {
      std::string error;
      if (applyValue(cfg, "MSG_ALLOWED_NODES", msg_nodes_value,
                     &error, false))
        ++r.applied;
      else
        r.errors.push_back(error);
    }
  }
  for (auto& [key, v] : deferred_ota) {
    // 2026-12-18: old PC LAN address moved .104 -> .105; a
    // pre-v5 saved URL whose HOST is the old address points
    // at another host and OTA fails kConnect (error=3).
    // Host part only: the old address appearing in a path or
    // as a prefix of a longer host must not match
    // (2026-12-22 audit).
    auto url_host_is = [](const std::string& url,
                          const char* host) {
      size_t scheme = url.find("://");
      if (scheme == std::string::npos) return false;
      size_t begin = scheme + 3;
      size_t end = url.find_first_of(":/", begin);
      if (end == std::string::npos) end = url.size();
      return url.compare(begin, end - begin, host) == 0;
    };
    bool old_host_url =
        key == "OTA_MANIFEST_URL" &&
        v.type == Value::Type::kString &&
        url_host_is(v.s, "192.168.10.111");
    bool unset_default =
        (key == "OTA_MANIFEST_URL" &&
         v.type == Value::Type::kString && v.s.empty()) ||
        (key == "OTA_AUTO_APPLY" &&
         v.type == Value::Type::kBool && !v.b);
    if (old_host_url &&
        !(version_seen && cfg.config_version >= 5)) {
      // Pre-version-5 old-host URL: keep the new default.
      // (The version-4 gate below previously let a version-4
      // file's old URL through -- 2026-12-22 audit.)
      r.errors.push_back(key +
                         " old-host URL in pre-version-5 "
                         "config; default kept");
    } else if (unset_default &&
               !(version_seen && cfg.config_version >= 4)) {
      // Pre-version-4 empty/false was the unset default; keep
      // the send_config.h default instead of disabling OTA.
      r.errors.push_back(key +
                         " unset in pre-version-4 config; "
                         "default kept");
    } else {
      std::string error;
      if (applyValue(cfg, key, v, &error, false))
        ++r.applied;
      else
        r.errors.push_back(error);
    }
  }
  cfg.config_version = 5;
  std::string why;
  if (!crossFieldOk(cfg, &why)) {
    // Inconsistent pair in the file: both keys back to defaults.
    cfg.ws_backoff_init_sec = defaults().ws_backoff_init_sec;
    cfg.ws_backoff_max_sec = defaults().ws_backoff_max_sec;
    r.errors.push_back(why + " (both kept at defaults)");
  }
  r.config = cfg;
  return r;
}

inline std::string toJson(const RuntimeConfig& c) {
  std::string out = "{\n";
  std::size_t n = 0;
  const KeySpec* specs = keySpecs(n);
  for (std::size_t i = 0; i < n; ++i) {
    out += "  \"";
    out += specs[i].name;
    out += "\": ";
    switch (specs[i].kind) {
      case KeyKind::kBool:
      case KeyKind::kInt:
        out += valueString(c, specs[i].name);
        break;
      case KeyKind::kEnum:
      case KeyKind::kString:
        // String values are validated to contain no quote/backslash.
        out += "\"" + valueString(c, specs[i].name) + "\"";
        break;
      case KeyKind::kHours: {
        out += "[";
        for (int h = 0; h < c.scheduled_test_hour_count; ++h) {
          if (h) out += ", ";
          out += std::to_string(c.scheduled_test_hours[h]);
        }
        out += "]";
        break;
      }
    }
    if (i + 1 < n) out += ",";
    out += "\n";
  }
  out += "}\n";
  return out;
}

}  // namespace runtime_config
}  // namespace jpeq_lite

// ---- LittleFS glue (Arduino only) ---------------------------------------
#ifdef ARDUINO
#include <LittleFS.h>

namespace jpeq_lite {
namespace runtime_config {

inline constexpr const char* kConfigPath = "/config.json";

// Missing file is not an error: defaults, applied=0.  The caller
// logs errors; a malformed file keeps defaults and is left in
// place (never overwritten silently at boot).
inline ParseResult loadFromLittleFs(const char* path = kConfigPath) {
  ParseResult r;
  File f = LittleFS.open(path, "r");
  if (!f) return r;
  std::string text;
  while (f.available() && text.size() <= 8192)
    text += static_cast<char>(f.read());
  f.close();
  return parseJson(text);
}

// Temp file + rename, same pattern as state_store: a power loss
// mid-write leaves the previous config (or a stray .tmp).
inline bool saveToLittleFs(const RuntimeConfig& cfg,
                           const char* path = kConfigPath) {
  std::string text = toJson(cfg);
  std::string tmp = std::string(path) + ".tmp";
  File f = LittleFS.open(tmp.c_str(), "w");
  if (!f) return false;
  std::size_t written = f.write(
      reinterpret_cast<const uint8_t*>(text.data()), text.size());
  f.close();
  if (written != text.size()) {
    LittleFS.remove(tmp.c_str());
    return false;
  }
  LittleFS.remove(path);
  return LittleFS.rename(tmp.c_str(), path);
}

}  // namespace runtime_config
}  // namespace jpeq_lite
#endif  // ARDUINO

// config_log_test.cpp -- host tests for runtime config externalisation
// (src/config/runtime_config.hpp), log persistence core
// (src/log/log_store.hpp) and log HTTP export decisions
// (src/log/log_http.hpp): parse/validation/defaults, serial value
// parsing, JSON round-trip, log line format/category, queue bounds,
// rotation decision, tail extraction, export request/chunk/retry/
// transport choice.
// Build/run: run_config_log_test.sh (g++ -std=c++17, ASan/UBSan).
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "JPEQLITE/src/config/runtime_config.hpp"
#include "JPEQLITE/src/log/log_http.hpp"
#include "JPEQLITE/src/log/log_store.hpp"

namespace rc = jpeq_lite::runtime_config;
namespace ls = jpeq_lite::log_store;
namespace lh = jpeq_lite::log_http;

static int g_checks = 0;
static int g_failures = 0;
#define CHECK(cond)                                              \
  do {                                                           \
    ++g_checks;                                                  \
    if (!(cond)) {                                               \
      ++g_failures;                                              \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    }                                                            \
  } while (0)

static bool hasError(const rc::ParseResult& r, const char* needle) {
  for (const auto& e : r.errors)
    if (e.find(needle) != std::string::npos) return true;
  return false;
}

int main() {
  // ---- defaults are the pre-externalisation behaviour ----
  rc::RuntimeConfig d = rc::defaults();
  CHECK(d.use_lora && d.use_mqtt && d.enable_discord);
  CHECK(d.enable_eew && d.enable_eq && d.enable_tsunami &&
        d.enable_warning && d.enable_megaquake &&
        d.enable_typhoon_info && d.enable_volcano &&
        d.enable_river_flood && d.enable_jalert && d.enable_map_url);
  CHECK(d.enable_typhoon_map_url);  // Python default ON (2026-12-17)
  CHECK(d.use_scheduled_test);
  CHECK(d.enable_relay);            // parity: ordinary node relays
  CHECK(d.ota_manifest_url[0] == '\0');  // OTA disabled by default
  CHECK(!d.ota_auto_apply);         // manual apply until signing
  CHECK(d.min_sendo_scale == 10 && d.eew_min_scale == 30);
  CHECK(d.eew_send_mode == rc::EewSendMode::kAll);
  CHECK(d.eew_map_url_mode == rc::EewMapUrlMode::kFirst);
  CHECK(d.jma_fetch_interval_sec == 60);
  CHECK(d.tsunami_fallback_interval_sec == 120);
  CHECK(d.ws_backoff_init_sec == 3 && d.ws_backoff_max_sec == 30);
  CHECK(d.startup_suppress_sec == 120);
  CHECK(d.warning_stale_hours == 6);
  CHECK(d.duplicate_suppress_sec == 15);
  CHECK(d.history_fetch_limit_eq == 100 &&
        d.history_fetch_limit_ts == 100);
  CHECK(d.log_max_file_size == 65536);
  CHECK(d.scheduled_test_hour_count == 5);
  CHECK(d.scheduled_test_hours[0] == 9 &&
        d.scheduled_test_hours[4] == 21);
  // #msg allowlist default: YN_3 only (YN_R id unconfirmed,
  // deliberately not guessed -- see runtime_config.hpp).
  CHECK(std::string(d.msg_allowed_nodes) == "!1457070d");
  CHECK(d.config_version == 5);

  // ---- empty object / missing keys keep defaults ----
  {
    auto r = rc::parseJson("{}");
    CHECK(!r.malformed && r.applied == 0 && r.errors.empty());
    CHECK(rc::equal(r.config, d));
  }
  {
    auto r = rc::parseJson("  { \"ENABLE_EQ\" : false }  ");
    CHECK(!r.malformed && r.applied == 1);
    CHECK(!r.config.enable_eq && r.config.enable_eew);
  }

  // ---- valid values of every kind ----
  {
    auto r = rc::parseJson(
        "{\"CONFIG_VERSION\":2,\"USE_LORA\":false,\"MIN_SENDO_SCALE\":10,"
        "\"EEW_MIN_SCALE\":30,\"EEW_SEND_MODE\":\"first_cancel\","
        "\"EEW_MAP_URL_MODE\":\"all\",\"JMA_FETCH_INTERVAL_SEC\":30,"
        "\"SCHEDULED_TEST_HOURS\":[0,6,18],"
        "\"LOG_MAX_FILE_SIZE\":131072}");
    CHECK(!r.malformed && r.errors.empty() && r.applied == 9);
    CHECK(!r.config.use_lora);
    CHECK(r.config.min_sendo_scale == 10);
    CHECK(r.config.eew_min_scale == 30);
    CHECK(r.config.eew_send_mode == rc::EewSendMode::kFirstCancel);
    CHECK(r.config.eew_map_url_mode == rc::EewMapUrlMode::kAll);
    CHECK(r.config.jma_fetch_interval_sec == 30);
    CHECK(r.config.scheduled_test_hour_count == 3);
    CHECK(r.config.scheduled_test_hours[1] == 6);
    CHECK(r.config.log_max_file_size == 131072);
  }

  // ---- invalid values rejected, defaults kept, others still apply ----
  {
    auto r = rc::parseJson(
        "{\"CONFIG_VERSION\":2,\"EEW_MIN_SCALE\":71,\"ENABLE_EQ\":\"yes\","
        "\"EEW_SEND_MODE\":\"sometimes\",\"JMA_FETCH_INTERVAL_SEC\":5,"
        "\"SCHEDULED_TEST_HOURS\":[9,9],\"ENABLE_TSUNAMI\":false}");
    CHECK(!r.malformed);
    CHECK(r.config.eew_min_scale == 30);       // rejected
    CHECK(r.config.enable_eq);                 // rejected (type)
    CHECK(r.config.eew_send_mode == rc::EewSendMode::kAll);
    CHECK(r.config.jma_fetch_interval_sec == 60);
    CHECK(r.config.scheduled_test_hour_count == 5);
    CHECK(!r.config.enable_tsunami);           // valid one applied
    CHECK(r.applied == 2);
    CHECK(hasError(r, "EEW_MIN_SCALE"));
    CHECK(hasError(r, "ENABLE_EQ"));
    CHECK(hasError(r, "EEW_SEND_MODE"));
    CHECK(hasError(r, "SCHEDULED_TEST_HOURS"));
  }
  // Range edges.
  // CONFIG_VERSION migration (2026-12-17): pre-version-2 files
  // keep defaults EQ>=1 EEW>=3 WX Lv.3 MW all; version 2 files
  // (TFT/serial changes) persist any in-range threshold.
  {
    auto r = rc::parseJson(
        "{\"EEW_MIN_SCALE\":45,\"MIN_SENDO_SCALE\":40}");
    CHECK(r.config.eew_min_scale == 30);
    CHECK(r.config.min_sendo_scale == 10);
    CHECK(r.config.weather_min_level == 3);
    CHECK(r.config.marine_min_level == 1);
    CHECK(r.config.enable_marine && r.config.enable_satellite);
  }
  {
    auto r = rc::parseJson(
        "{\"CONFIG_VERSION\":2,\"EEW_MIN_SCALE\":45,"
        "\"MIN_SENDO_SCALE\":40,\"WEATHER_MIN_LEVEL\":2,"
        "\"MARINE_MIN_LEVEL\":2,\"ENABLE_MARINE\":false,"
        "\"DISPLAY_BRIGHTNESS\":50,\"DISPLAY_AUTO_OFF_SEC\":60}");
    CHECK(r.config.eew_min_scale == 45);
    CHECK(r.config.min_sendo_scale == 40);
    CHECK(r.config.weather_min_level == 2);
    CHECK(r.config.marine_min_level == 2);
    CHECK(!r.config.enable_marine);
    CHECK(r.config.display_brightness == 50);
    CHECK(r.config.display_auto_off_sec == 60);
    // Round-trip keeps version 2 + thresholds.
    auto r2 = rc::parseJson(rc::toJson(r.config));
    CHECK(rc::equal(r.config, r2.config));
  }
  CHECK(rc::parseJson(
            "{\"CONFIG_VERSION\":2,\"EEW_MIN_SCALE\":0}")
            .config.eew_min_scale == 0);
  CHECK(rc::parseJson("{\"EEW_MIN_SCALE\":-1}").applied == 0);
  CHECK(rc::parseJson("{\"LOG_MAX_FILE_SIZE\":4095}").applied == 0);
  CHECK(rc::parseJson("{\"LOG_MAX_FILE_SIZE\":131073}").applied == 0);
  CHECK(rc::parseJson("{\"SCHEDULED_TEST_HOURS\":[]}").applied == 0);
  CHECK(rc::parseJson("{\"SCHEDULED_TEST_HOURS\":[24]}").applied == 0);
  CHECK(rc::parseJson(
            "{\"SCHEDULED_TEST_HOURS\":[0,1,2,3,4,5,6,7,8]}")
            .applied == 0);
  // Cross-field: backoff max below init is rejected, init kept.
  {
    auto r = rc::parseJson(
        "{\"WS_BACKOFF_INIT\":60,\"WS_BACKOFF_MAX\":30}");
    // Inconsistent pair: both back to defaults.
    CHECK(r.config.ws_backoff_init_sec == 3);
    CHECK(r.config.ws_backoff_max_sec == 30);
    CHECK(hasError(r, "WS_BACKOFF_MAX"));
    // Consistent pair applies regardless of key order.
    auto ok = rc::parseJson(
        "{\"WS_BACKOFF_INIT\":60,\"WS_BACKOFF_MAX\":90}");
    CHECK(ok.config.ws_backoff_init_sec == 60);
    CHECK(ok.config.ws_backoff_max_sec == 90);
    CHECK(ok.errors.empty());
  }

  // ---- unknown + secret keys reported and ignored ----
  {
    auto r = rc::parseJson(
        "{\"NOPE\":1,\"WIFI_PASS\":\"x\",\"ALERT_SMTP_PASSWORD\":\"y\","
        "\"JPEQ_DISCORD_WEBHOOK\":\"z\",\"ENABLE_EQ\":false}");
    CHECK(!r.config.enable_eq && r.applied == 1);
    CHECK(hasError(r, "NOPE"));
    CHECK(hasError(r, "secret"));
    // No secret value is echoed into errors.
    for (const auto& e : r.errors) CHECK(e.find("\"x\"") ==
                                        std::string::npos);
  }
  // Duplicate key: first wins, second reported.
  {
    auto r = rc::parseJson(
        "{\"ENABLE_EQ\":false,\"ENABLE_EQ\":true}");
    CHECK(!r.config.enable_eq);
    CHECK(hasError(r, "duplicate"));
  }

  // ---- malformed files: all defaults, nothing half-applied ----
  for (const char* bad :
       {"", "not json", "{\"ENABLE_EQ\":false", "{\"ENABLE_EQ\":}",
        "{\"ENABLE_EQ\":false} trailing", "[1,2]",
        "{\"EEW_MIN_SCALE\":30.5}", "{\"ENABLE_EQ\":null}",
        "{\"ENABLE_EQ\":{\"x\":1}}", "{ENABLE_EQ:false}",
        "{\"ENABLE_EQ\":false,}"}) {
    auto r = rc::parseJson(bad);
    CHECK(r.malformed);
    CHECK(rc::equal(r.config, d));
    CHECK(r.applied == 0);
  }
  {
    std::string big(9000, ' ');
    auto r = rc::parseJson(big);
    CHECK(r.malformed && rc::equal(r.config, d));
  }

  // ---- JSON round-trip ----
  {
    rc::RuntimeConfig c = d;
    c.enable_volcano = false;
    c.eew_min_scale = 20;
    c.eew_send_mode = rc::EewSendMode::kFirstCancel;
    c.eew_map_url_mode = rc::EewMapUrlMode::kNone;
    c.scheduled_test_hour_count = 2;
    c.scheduled_test_hours[0] = 0;
    c.scheduled_test_hours[1] = 23;
    std::string json = rc::toJson(c);
    auto r = rc::parseJson(json);
    CHECK(!r.malformed && r.errors.empty());
    CHECK(rc::equal(r.config, c));
    // Serialised form carries no secret-looking keys.
    CHECK(json.find("PASS") == std::string::npos);
    CHECK(json.find("WEBHOOK") == std::string::npos);
  }

  // ---- serial value parsing (cfg set) ----
  {
    rc::Value v;
    std::string err;
    CHECK(rc::parseSerialValue("ENABLE_EQ", "off", v, &err));
    rc::RuntimeConfig c = d;
    CHECK(rc::applyValue(c, "ENABLE_EQ", v, &err) && !c.enable_eq);
    CHECK(rc::parseSerialValue("ENABLE_EQ", "1", v, &err));
    CHECK(rc::applyValue(c, "ENABLE_EQ", v, &err) && c.enable_eq);
    CHECK(!rc::parseSerialValue("ENABLE_EQ", "maybe", v, &err));
    CHECK(rc::parseSerialValue("EEW_MIN_SCALE", "20", v, &err));
    CHECK(rc::applyValue(c, "EEW_MIN_SCALE", v, &err));
    CHECK(c.eew_min_scale == 20);
    CHECK(!rc::parseSerialValue("EEW_MIN_SCALE", "20x", v, &err));
    CHECK(rc::parseSerialValue("EEW_MIN_SCALE", "999", v, &err));
    CHECK(!rc::applyValue(c, "EEW_MIN_SCALE", v, &err));
    CHECK(c.eew_min_scale == 20);  // kept after rejection
    CHECK(rc::parseSerialValue("EEW_SEND_MODE", "first_cancel", v,
                               &err));
    CHECK(rc::applyValue(c, "EEW_SEND_MODE", v, &err));
    CHECK(rc::parseSerialValue("SCHEDULED_TEST_HOURS", "9,12,15", v,
                               &err));
    CHECK(rc::applyValue(c, "SCHEDULED_TEST_HOURS", v, &err));
    CHECK(c.scheduled_test_hour_count == 3);
    CHECK(!rc::parseSerialValue("SCHEDULED_TEST_HOURS", "9,,12", v,
                                &err));
    CHECK(!rc::parseSerialValue("WIFI_PASS", "x", v, &err));
    CHECK(err.find("secret") != std::string::npos);
    CHECK(!rc::parseSerialValue("NOPE", "1", v, &err));
    CHECK(rc::valueString(c, "EEW_MIN_SCALE") == "20");
    CHECK(rc::valueString(c, "SCHEDULED_TEST_HOURS") == "9,12,15");
    CHECK(rc::valueString(c, "EEW_SEND_MODE") == "first_cancel");
  }

  // ---- relay + OTA keys ----
  {
    auto r = rc::parseJson(
        "{\"ENABLE_RELAY\":false,\"OTA_AUTO_APPLY\":true,"
        "\"OTA_MANIFEST_URL\":\"http://192.168.10.111:8765/manifest.json\"}");
    CHECK(!r.malformed && r.errors.empty() && r.applied == 3);
    CHECK(!r.config.enable_relay && r.config.ota_auto_apply);
    CHECK(std::string(r.config.ota_manifest_url) ==
          "http://192.168.10.111:8765/manifest.json");
    // Round-trip carries the string key.
    auto r2 = rc::parseJson(rc::toJson(r.config));
    CHECK(!r2.malformed && r2.errors.empty());
    CHECK(rc::equal(r2.config, r.config));
    // Rejected URLs: userinfo, non-http scheme, spaces, fragment.
    for (const char* bad :
         {"http://user:pass@192.168.10.111/m.json",
          "ftp://192.168.10.111/m.json",
          "http://192.168.10.111/m.json#frag",
          "192.168.10.111/m.json", "http:///m.json"}) {
      std::string json = "{\"OTA_MANIFEST_URL\":\"";
      json += bad;
      json += "\"}";
      auto rb = rc::parseJson(json);
      CHECK(rb.applied == 0);
      CHECK(rb.config.ota_manifest_url[0] == '\0');
    }
    // Empty string with no CONFIG_VERSION is the pre-version-4
    // unset default: the built-in default is kept and the key
    // is not applied (2026-12-22 audit; this expectation was
    // stale).  At version 5 the empty disabled form applies.
    auto re = rc::parseJson("{\"OTA_MANIFEST_URL\":\"\"}");
    CHECK(re.applied == 0 && re.config.ota_manifest_url[0] == '\0');
    auto re5 = rc::parseJson(
        "{\"CONFIG_VERSION\":5,\"OTA_MANIFEST_URL\":\"\"}");
    CHECK(re5.applied == 2 && re5.config.ota_manifest_url[0] == '\0');
    // Old-host OTA URL migration (pre-version-5): a version-4
    // file still carrying the old LAN host must migrate to the
    // default, not apply the stale URL.
    auto old_host4 = rc::parseJson(
        "{\"CONFIG_VERSION\":4,\"OTA_MANIFEST_URL\":"
        "\"http://192.168.10.111:8766/ota/manifest.json\"}");
    CHECK(old_host4.config.ota_manifest_url[0] == '\0');
    CHECK(hasError(old_host4, "OTA_MANIFEST_URL"));
    // Version 5: the operator's URL is respected as-is.
    auto old_host5 = rc::parseJson(
        "{\"CONFIG_VERSION\":5,\"OTA_MANIFEST_URL\":"
        "\"http://192.168.10.111:8766/ota/manifest.json\"}");
    CHECK(std::string(old_host5.config.ota_manifest_url) ==
          "http://192.168.10.111:8766/ota/manifest.json");
    // Host-part matching only: old address in the path, or as
    // a prefix of a longer host, is not the old host.
    auto path_old = rc::parseJson(
        "{\"CONFIG_VERSION\":4,\"OTA_MANIFEST_URL\":"
        "\"http://192.0.2.1/192.168.10.111/manifest.json\"}");
    CHECK(std::string(path_old.config.ota_manifest_url) ==
          "http://192.0.2.1/192.168.10.111/manifest.json");
    auto longer_host = rc::parseJson(
        "{\"CONFIG_VERSION\":4,\"OTA_MANIFEST_URL\":"
        "\"http://192.168.10.111.example.com/manifest.json\"}");
    CHECK(std::string(longer_host.config.ota_manifest_url) ==
          "http://192.168.10.111.example.com/manifest.json");
    // Serial: set, then "-" clears.
    rc::Value v;
    std::string err;
    rc::RuntimeConfig c = d;
    CHECK(rc::parseSerialValue(
        "OTA_MANIFEST_URL", "https://example.com/manifest.json", v,
        &err));
    CHECK(rc::applyValue(c, "OTA_MANIFEST_URL", v, &err));
    CHECK(rc::valueString(c, "OTA_MANIFEST_URL") ==
          "https://example.com/manifest.json");
    CHECK(rc::parseSerialValue("OTA_MANIFEST_URL", "-", v, &err));
    CHECK(rc::applyValue(c, "OTA_MANIFEST_URL", v, &err));
    CHECK(c.ota_manifest_url[0] == '\0');
    CHECK(rc::parseSerialValue("ENABLE_RELAY", "off", v, &err));
    CHECK(rc::applyValue(c, "ENABLE_RELAY", v, &err) &&
          !c.enable_relay);
  }

  // ---- #msg allowlist (MSG_ALLOWED_NODES) ----
  {
    // Explicit list applies at any version; spaces/case kept.
    auto r = rc::parseJson(
        "{\"MSG_ALLOWED_NODES\":\"!1457070d, !AABBCCDD\"}");
    CHECK(r.applied == 1 && r.errors.empty());
    CHECK(std::string(r.config.msg_allowed_nodes) ==
          "!1457070d, !AABBCCDD");
    // Pre-version-3 empty = old unset default: YN_3 kept.
    auto old = rc::parseJson(
        "{\"CONFIG_VERSION\":2,\"MSG_ALLOWED_NODES\":\"\"}");
    CHECK(std::string(old.config.msg_allowed_nodes) ==
          "!1457070d");
    CHECK(old.config.config_version == 5);
    auto nover = rc::parseJson("{\"MSG_ALLOWED_NODES\":\"\"}");
    CHECK(std::string(nover.config.msg_allowed_nodes) ==
          "!1457070d");
    // Version-3 empty = operator cleared it: nobody, respected.
    auto cleared = rc::parseJson(
        "{\"CONFIG_VERSION\":3,\"MSG_ALLOWED_NODES\":\"\"}");
    CHECK(cleared.applied == 2);  // CONFIG_VERSION + the list
    CHECK(cleared.config.msg_allowed_nodes[0] == '\0');
    // Round-trip of the cleared form stays cleared (version 3).
    auto rt = rc::parseJson(rc::toJson(cleared.config));
    CHECK(rc::equal(rt.config, cleared.config));
    // Malformed ids rejected, default kept (typo must not
    // silently lock out / half-apply).
    for (const char* bad :
         {"1457070d", "!1457070", "!1457070dd", "!1457070g",
          "!1457070d,", ",!1457070d", "!1457070d,,!aabbccdd",
          "!!1457070d"}) {
      std::string json = "{\"CONFIG_VERSION\":3,"
                         "\"MSG_ALLOWED_NODES\":\"";
      json += bad;
      json += "\"}";
      auto rb = rc::parseJson(json);
      CHECK(std::string(rb.config.msg_allowed_nodes) ==
            "!1457070d");
      CHECK(hasError(rb, "MSG_ALLOWED_NODES"));
    }
    // OTA version-4 migration: pre-version-4 empty/false are
    // the old unset defaults (repository default: disabled, so
    // still empty/off, but reported); an explicit URL applies
    // at any version; version-4 empty/false are respected.
    auto ota_old = rc::parseJson(
        "{\"CONFIG_VERSION\":3,\"OTA_MANIFEST_URL\":\"\","
        "\"OTA_AUTO_APPLY\":false}");
    CHECK(ota_old.config.ota_manifest_url[0] == '\0' &&
          !ota_old.config.ota_auto_apply);
    CHECK(ota_old.config.config_version == 5);
    CHECK(hasError(ota_old, "OTA_MANIFEST_URL"));
    auto ota_set = rc::parseJson(
        "{\"CONFIG_VERSION\":3,\"OTA_MANIFEST_URL\":"
        "\"http://192.0.2.1:8766/ota/manifest.json\","
        "\"OTA_AUTO_APPLY\":true}");
    CHECK(std::string(ota_set.config.ota_manifest_url) ==
          "http://192.0.2.1:8766/ota/manifest.json");
    CHECK(ota_set.config.ota_auto_apply);
    auto ota_off = rc::parseJson(
        "{\"CONFIG_VERSION\":4,\"OTA_MANIFEST_URL\":\"\","
        "\"OTA_AUTO_APPLY\":false}");
    CHECK(ota_off.applied == 3 && ota_off.errors.empty());
    // Serial: set a list, then "-" clears (fail closed).
    rc::Value v;
    std::string err;
    rc::RuntimeConfig c = d;
    CHECK(rc::parseSerialValue("MSG_ALLOWED_NODES",
                               "!1457070d,!aabbccdd", v, &err));
    CHECK(rc::applyValue(c, "MSG_ALLOWED_NODES", v, &err));
    CHECK(rc::valueString(c, "MSG_ALLOWED_NODES") ==
          "!1457070d,!aabbccdd");
    CHECK(rc::parseSerialValue("MSG_ALLOWED_NODES", "-", v, &err));
    CHECK(rc::applyValue(c, "MSG_ALLOWED_NODES", v, &err));
    CHECK(c.msg_allowed_nodes[0] == '\0');
    CHECK(rc::parseSerialValue("MSG_ALLOWED_NODES", "!xyz", v,
                               &err));
    CHECK(!rc::applyValue(c, "MSG_ALLOWED_NODES", v, &err));
  }

  // ---- log timestamp / category / line format ----
  // 2026-12-13 22:30:01 JST = 2026-12-13 13:30:01 UTC.
  CHECK(ls::formatTimestamp(1797168601, 0) ==
        "2026-12-13 22:30:01");
  CHECK(ls::formatTimestamp(0, 123456) == "U+123s");
  CHECK(ls::formatTimestamp(1577836800, 5000) == "U+5s");
  CHECK(ls::categoryOf("[wx] R8 sweep") == "weather");
  CHECK(ls::categoryOf("[eew] deferred") == "eew");
  CHECK(ls::categoryOf("[eq] x") == "eq");
  CHECK(ls::categoryOf("[tsu] x") == "tsunami");
  CHECK(ls::categoryOf("[vol] x") == "volcano");
  CHECK(ls::categoryOf("[ty] x") == "typhoon");
  CHECK(ls::categoryOf("[mega] x") == "megaquake");
  CHECK(ls::categoryOf("[dm] command") == "dm");
  CHECK(ls::categoryOf("[tx 22:30:01 prio=1] text") == "send");
  CHECK(ls::categoryOf("[ws] P2PQuake connected") == "fetch");
  CHECK(ls::categoryOf("[mqtt] connected") == "mqtt");
  CHECK(ls::categoryOf("[cfg] saved") == "system");
  CHECK(ls::categoryOf("plain message") == "system");
  CHECK(ls::categoryOf("[future] x") == "future");
  CHECK(ls::categoryOf("[mw] x") == "marine");
  CHECK(ls::categoryOf("[relay] tx") == "relay");
  CHECK(ls::categoryOf("[sat] x") == "satellite");
  {
    std::string line = ls::formatLine(1797168601, 0, ls::Level::kWarn,
                                      "[wx] outage\nsecond\tline");
    CHECK(line == "2026-12-13 22:30:01 [WARNING] weather: "
                  "[wx] outage second line");
    std::string long_msg(400, 'x');
    std::string capped =
        ls::formatLine(0, 0, ls::Level::kInfo, long_msg);
    CHECK(capped.size() == ls::kMaxLineBytes);
    CHECK(capped.back() == '>');
  }

  // ---- log queue bounds + dropped accounting ----
  {
    ls::LogQueue q(3);
    CHECK(q.push("a") && q.push("b") && q.push("c"));
    CHECK(!q.push("d") && !q.push("e"));
    CHECK(q.dropped() == 2);
    auto first = q.drain(2);
    CHECK(first.size() == 2 && first[0] == "a" && first[1] == "b");
    CHECK(q.size() == 1);
    CHECK(q.push("d"));
    auto rest = q.drain(10);
    CHECK(rest.size() == 2 && rest[0] == "c" && rest[1] == "d");
    CHECK(q.takeDropped() == 2 && q.dropped() == 0);
    CHECK(q.drain(10).empty());
  }

  // ---- rotation decision ----
  CHECK(!ls::shouldRotate(0, 100, 65536));
  CHECK(!ls::shouldRotate(65436, 100, 65536));  // exactly fills
  CHECK(ls::shouldRotate(65437, 100, 65536));
  CHECK(ls::shouldRotate(65536, 1, 65536));
  CHECK(!ls::shouldRotate(0, 70000, 65536));  // empty: always write

  // ---- timely export parking decision ----
  CHECK(!ls::shouldParkForExport(ls::kLogExportIntervalMs - 1,
                                 100, 0, 0, false));
  CHECK(ls::shouldParkForExport(ls::kLogExportIntervalMs,
                                100, 0, 0, false));
  CHECK(ls::shouldParkForExport(ls::kLogExportIntervalMs,
                                0, 100, 0, false));
  CHECK(!ls::shouldParkForExport(ls::kLogExportIntervalMs,
                                 0, 0, 0, false));
  CHECK(!ls::shouldParkForExport(ls::kLogExportIntervalMs,
                                 100, 0, 1, false));
  CHECK(!ls::shouldParkForExport(ls::kLogExportIntervalMs,
                                 100, 0, 0, true));

  // ---- tail extraction across generations ----
  {
    std::string text = "old1\nold2\nnew1\nnew2\nnew3\n";
    auto tail = ls::tailLines(text, 2);
    CHECK(tail.size() == 2 && tail[0] == "new2" && tail[1] == "new3");
    CHECK(ls::tailLines(text, 10).size() == 5);
    CHECK(ls::tailLines("", 5).empty());
    auto torn = ls::tailLines("a\npartial-no-newline", 5);
    CHECK(torn.size() == 2 && torn[1] == "partial-no-newline");
    CHECK(ls::tailLines("\n\n", 5).empty());
    std::string mixed =
        "2026-12-13 22:30:01 [INFO] weather: [wx] a\n"
        "2026-12-13 22:30:02 [INFO] marine: [mw] b\n"
        "2026-12-13 22:30:03 [INFO] weather: [wx] c\n";
    auto wx = ls::tailLinesCategory(mixed, 10, "weather");
    CHECK(wx.size() == 2 && wx[1].find("[wx] c") != std::string::npos);
    CHECK(ls::tailLinesCategory(mixed, 1, "weather").size() == 1);
    CHECK(ls::tailLinesCategory(mixed, 10, "").size() == 3);
    CHECK(ls::tailLinesCategory(mixed, 10, "eew").empty());
  }

  // ---- categorized log-mail attachments (rotation mail) ----
  {
    std::string text =
        "2026-12-17 10:00:01 [INFO] weather: [wx] a\n"
        "2026-12-17 10:00:02 [INFO] marine: [mw] b\n"
        "2026-12-17 10:00:03 [INFO] weather: [wx] c\n"
        "garbage line\n";
    auto bodies = ls::categorizedLogAttachments(text, ls::kLogMailMaxAttachment);
    CHECK(bodies.size() == 1);
    CHECK(bodies[0].find("=== weather ===") != std::string::npos);
    CHECK(bodies[0].find("[wx] a") < bodies[0].find("[wx] c"));
    CHECK(bodies[0].find("=== marine ===") >
          bodies[0].find("[wx] c"));
    CHECK(bodies[0].find("=== system ===") != std::string::npos);
    CHECK(ls::categorizedLogAttachments("", ls::kLogMailMaxAttachment).empty());
    CHECK(ls::kLogMailMaxAttachment == 50000);
    // Chunking respects the cap.
    std::string big;
    for (int i = 0; i < 200; ++i)
      big += "2026-12-17 10:00:01 [INFO] weather: [wx] line " +
             std::to_string(i) + "\n";
    auto chunks = ls::categorizedLogAttachments(big, 1024);
    CHECK(chunks.size() > 1);
    bool capped = true;
    for (const auto& c : chunks)
      if (c.size() > 1024) capped = false;
    CHECK(capped);
    CHECK(ls::categoryOfLine(
              "2026-12-17 10:00:01 [INFO] marine: [mw] b") ==
          "marine");
    CHECK(ls::categoryOfLine("garbage") == "system");
    // Attachment filename: JST stamp, part suffix, uptime form.
    // 2026-12-17 18:04:53 JST = epoch 1797498293.
    CHECK(ls::logAttachmentFilename(1797498293, 0, 1, 1) ==
          "jpeqlite-log-20261217-180453.log");
    CHECK(ls::logAttachmentFilename(1797498293, 0, 2, 3) ==
          "jpeqlite-log-20261217-180453-part2of3.log");
    CHECK(ls::logAttachmentFilename(0, 123456, 1, 1) ==
          "jpeqlite-log-uptime123s.log");
  }

  // ---- log HTTP export to the old JPEQ PC (2026-12-17) ----
  {
    lh::LogHttpConfig cfg;
    CHECK(!lh::configured(cfg));  // empty host = disabled
    cfg.host = "192.168.10.111";
    CHECK(lh::configured(cfg));
    CHECK(cfg.port == 8765);
    CHECK(std::string(cfg.path) == "/jpeqlite/log");
    cfg.port = 0;
    CHECK(!lh::configured(cfg));
    cfg.port = 8765;
    cfg.path = "jpeqlite/log";  // must start with '/'
    CHECK(!lh::configured(cfg));
    cfg.path = "/jpeqlite/log\r\nX-Evil: 1";
    CHECK(!lh::configured(cfg));  // header injection refused
    cfg.path = "/jpeqlite/log";
    cfg.host = "192.168.10.111/evil";
    CHECK(!lh::configured(cfg));
    cfg.host = "192.168.10.111";
    cfg.token = "a b";
    CHECK(!lh::configured(cfg));
    cfg.token = "";

    // Request head: raw chunk, filename header, no token header
    // when unset; token header appears when set.
    std::string head = lh::buildRequestHead(
        cfg, "jpeqlite-log-20261217-180453.log", 1234);
    CHECK(head.rfind("POST /jpeqlite/log HTTP/1.1\r\n", 0) == 0);
    CHECK(head.find("Host: 192.168.10.111:8765\r\n") !=
          std::string::npos);
    CHECK(head.find("Content-Length: 1234\r\n") !=
          std::string::npos);
    CHECK(head.find("X-JPEQLITE-Filename: "
                    "jpeqlite-log-20261217-180453.log\r\n") !=
          std::string::npos);
    CHECK(head.find("X-JPEQLITE-Token") == std::string::npos);
    CHECK(head.size() >= 4 &&
          head.compare(head.size() - 4, 4, "\r\n\r\n") == 0);
    cfg.token = "s3cret-test-value";
    head = lh::buildRequestHead(cfg, "jpeqlite-log-x.log", 1);
    CHECK(head.find("X-JPEQLITE-Token: s3cret-test-value\r\n") !=
          std::string::npos);
    cfg.token = "";
    cfg.port = 80;
    head = lh::buildRequestHead(cfg, "jpeqlite-log-x.log", 1);
    CHECK(head.find("Host: 192.168.10.111\r\n") !=
          std::string::npos);
    cfg.port = 8765;

    // Filename rule matches the receiver's.
    CHECK(lh::validLogFilename(
        ls::logAttachmentFilename(1797498293, 0, 1, 1)));
    CHECK(lh::validLogFilename("jpeqlite-log-uptime123s.log"));
    CHECK(!lh::validLogFilename("../escape.log"));
    CHECK(!lh::validLogFilename("a/b.log"));
    CHECK(!lh::validLogFilename(".hidden.log"));
    CHECK(!lh::validLogFilename("x.txt"));
    CHECK(!lh::validLogFilename("x..log"));
    CHECK(!lh::validLogFilename(""));

    // Response status parsing.
    CHECK(lh::parseResponseStatus(
              "HTTP/1.1 201 Created\r\nContent-Length: 2\r\n\r\n") ==
          201);
    CHECK(lh::parseResponseStatus("HTTP/1.1 200 OK\r\n\r\n") ==
          200);
    CHECK(lh::parseResponseStatus("HTTP/1.1 500 No\r\n\r\n") ==
          500);
    CHECK(lh::parseResponseStatus("garbage") == -1);
    CHECK(lh::parseResponseStatus("") == -1);
    CHECK(lh::isSuccessStatus(200) && lh::isSuccessStatus(201) &&
          lh::isSuccessStatus(204));
    CHECK(!lh::isSuccessStatus(0) && !lh::isSuccessStatus(403) &&
          !lh::isSuccessStatus(500));

    // Chunk sizing never splits a line.
    CHECK(lh::chunkBytes("abc\ndef\n", 100) == 8);
    CHECK(lh::chunkBytes("abc\ndef\nghi\n", 8) == 8);
    CHECK(lh::chunkBytes("abc\ndef\nghi\n", 7) == 4);
    CHECK(lh::chunkBytes("abcdef", 3) == 3);  // no newline: cap
    CHECK(lh::chunkBytes("", 10) == 0);
    CHECK(lh::kHttpChunkMaxBytes == 128 * 1024);
    CHECK(lh::kMailChunkMaxBytes == 512 * 1024);

    // Retry backoff: 1 min, 5 min, then 10 min.
    CHECK(lh::retryDelayMs(1) == 60000);
    CHECK(lh::retryDelayMs(2) == 300000);
    CHECK(lh::retryDelayMs(3) == 600000);
    CHECK(lh::retryDelayMs(99) == 600000);

    // Transport choice: HTTP primary, mail only on the
    // long-outage / backlog triggers, previous mail-only
    // behaviour when HTTP is unconfigured, pending when
    // neither is configured.
    using T = lh::Transport;
    CHECK(lh::chooseTransport(true, true, 0, 65536) == T::kHttp);
    CHECK(lh::chooseTransport(true, false, 0, 65536) == T::kHttp);
    // Log mail is disabled entirely (2026-12-18): even with
    // HTTP unconfigured and mail configured, logs stay
    // pending instead of mailing.
    CHECK(lh::chooseTransport(false, true, 0, 65536) == T::kNone);
    CHECK(lh::chooseTransport(false, true,
                              lh::kMailFallbackFailAgeMs * 2,
                              1 << 20) == T::kNone);
    CHECK(lh::chooseTransport(false, false, 0, 65536) == T::kNone);
    // Failing for less than a day, backlog small: keep trying
    // HTTP, the PC folder is where the logs belong.
    CHECK(lh::chooseTransport(true, true, 3600000, 65536) ==
          T::kHttp);
    // A full day of failures: mail fallback.
    CHECK(lh::chooseTransport(true, true,
                              lh::kMailFallbackFailAgeMs,
                              65536) == T::kHttp);
    // Backlog past the pressure bound while failing: mail.
    CHECK(lh::chooseTransport(
              true, true, 60000,
              lh::kMailFallbackPendingBytes + 1) == T::kHttp);
    // Large backlog but HTTP has not failed (just accumulated):
    // HTTP first, it drains a chunk per round.
    CHECK(lh::chooseTransport(
              true, true, 0,
              lh::kMailFallbackPendingBytes + 1) == T::kHttp);
    // Mail fallback due but mail unconfigured: keep HTTP.
    CHECK(lh::chooseTransport(true, false,
                              lh::kMailFallbackFailAgeMs * 2,
                              1 << 20) == T::kHttp);
  }

  std::printf("config_log_test: %d checks, %d failures\n", g_checks,
              g_failures);
  return g_failures == 0 ? 0 : 1;
}

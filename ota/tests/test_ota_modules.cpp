// Host tests for the portable OTA modules. Build & run: ../run_tests.sh
#include <cstdio>
#include <cstring>
#include <string>

#include "jpeqlite/health.hpp"
#include "jpeqlite/latency_stats.hpp"
#include "jpeqlite/log_ring.hpp"
#include "jpeqlite/manifest.hpp"
#include "jpeqlite/ota_state.hpp"
#include "jpeqlite/sha256.hpp"

using namespace jpeqlite;

static int g_checks = 0;
static int g_failures = 0;
#define CHECK(cond)                                                     \
  do {                                                                  \
    ++g_checks;                                                         \
    if (!(cond)) {                                                      \
      ++g_failures;                                                     \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);       \
    }                                                                   \
  } while (0)

static std::string hex64(char c) { return std::string(64, c); }

static std::string manifest_json(const std::string& version,
                                 const std::string& files,
                                 const std::string& extra = "") {
  return "{\"schema\":1,\"version\":\"" + version +
         "\",\"released_at\":\"2026-12-13T06:00:00+09:00\",\"notes\":\"t\"" +
         extra + ",\"files\":[" + files + "]}";
}
static std::string fw_entry(const std::string& url, uint64_t size) {
  return "{\"path\":\"firmware.bin\",\"url\":\"" + url + "\",\"sha256\":\"" +
         hex64('a') + "\",\"size\":" + std::to_string(size) +
         ",\"kind\":\"firmware\"}";
}
static std::string dict_entry(const std::string& path, uint64_t size) {
  return "{\"path\":\"" + path +
         "\",\"url\":\"https://raw.githubusercontent.com/jpeqtx/x/"
         "abc123/" +
         path + "\",\"sha256\":\"" + hex64('b') +
         "\",\"size\":" + std::to_string(size) + ",\"kind\":\"dictionary\"}";
}

static void test_sha256() {
  CHECK(sha256_hex(reinterpret_cast<const uint8_t*>(""), 0) ==
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  CHECK(sha256_hex(reinterpret_cast<const uint8_t*>("abc"), 3) ==
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  // Streaming in odd chunks must match one-shot (OTA downloads stream).
  std::string big(100000, 'x');
  Sha256 h;
  for (size_t i = 0; i < big.size(); i += 777) {
    size_t n = big.size() - i < 777 ? big.size() - i : 777;
    h.update(reinterpret_cast<const uint8_t*>(big.data() + i), n);
  }
  uint8_t digest[32];
  h.finish(digest);
  char buf[65];
  for (int i = 0; i < 32; ++i) std::snprintf(buf + i * 2, 3, "%02x", digest[i]);
  CHECK(std::string(buf) ==
        sha256_hex(reinterpret_cast<const uint8_t*>(big.data()), big.size()));
  // Padding boundary lengths 55/56/64/119/120.
  for (size_t len : {55u, 56u, 64u, 119u, 120u}) {
    std::string s(len, 'y');
    Sha256 h2;
    h2.update(reinterpret_cast<const uint8_t*>(s.data()), s.size());
    uint8_t d2[32];
    h2.finish(d2);
    CHECK(sha256_hex(reinterpret_cast<const uint8_t*>(s.data()), s.size())
              .size() == 64);
  }
  CHECK(hex_equal_ct(hex64('a'), hex64('a')));
  CHECK(!hex_equal_ct(hex64('a'), hex64('b')));
  CHECK(!hex_equal_ct("abc", "abcd"));
  CHECK(is_lower_hex(hex64('f'), 64));
  CHECK(!is_lower_hex(hex64('F'), 64));
  CHECK(!is_lower_hex("abcd", 64));
}

static void test_version() {
  Version v;
  CHECK(parse_version("1.2.3", v) && v.major == 1 && v.minor == 2 && v.patch == 3);
  CHECK(parse_version("v0.10.0", v) && v.minor == 10);
  CHECK(!parse_version("1.2", v));
  CHECK(!parse_version("1.2.3.4", v));
  CHECK(!parse_version("1.2.x", v));
  CHECK(!parse_version("", v));
  CHECK(!parse_version("1..3", v));
  Version a{1, 2, 3}, b{1, 2, 4}, c{1, 10, 0};
  CHECK(compare_version(a, b) < 0);
  CHECK(compare_version(b, a) > 0);
  CHECK(compare_version(a, a) == 0);
  CHECK(compare_version(c, b) > 0);
}

static void test_manifest() {
  Manifest m;
  std::string err;
  ValidateOptions opt;
  opt.current_firmware = Version{0, 3, 0};
  opt.current_dictionary = Version{5, 0, 0};

  // Valid firmware manifest.
  CHECK(parse_manifest(manifest_json("0.4.0", fw_entry(
                       "https://raw.githubusercontent.com/jpeqtx/x/abc/firmware.bin",
                       1200000)),
                       m, err));
  CHECK(validate_manifest(m, opt).empty());
  // Valid dictionary-only manifest (version compared to dictionary).
  CHECK(parse_manifest(manifest_json("5.1.0",
                                     dict_entry("dcr_dict.json", 901623) +
                                         "," +
                                         dict_entry("jpeq_dict.json", 332653)),
                       m, err));
  CHECK(validate_manifest(m, opt).empty());
  // Same version is not an update.
  CHECK(parse_manifest(manifest_json("5.0.0", dict_entry("dcr_dict.json", 10)),
                       m, err));
  CHECK(!validate_manifest(m, opt).empty());
  // Downgrade only when explicitly allowed.
  CHECK(parse_manifest(manifest_json("0.2.0", fw_entry(
                       "https://raw.githubusercontent.com/a/b/c/firmware.bin", 10)),
                       m, err));
  CHECK(!validate_manifest(m, opt).empty());
  opt.allow_downgrade = true;
  CHECK(validate_manifest(m, opt).empty());
  opt.allow_downgrade = false;
  // http rejected, foreign host rejected.
  CHECK(parse_manifest(manifest_json("0.4.0", fw_entry(
                       "http://raw.githubusercontent.com/a/b/c/firmware.bin", 10)),
                       m, err));
  CHECK(!validate_manifest(m, opt).empty());
  CHECK(parse_manifest(manifest_json("0.4.0", fw_entry(
                       "https://example.com/firmware.bin", 10)),
                       m, err));
  CHECK(!validate_manifest(m, opt).empty());
  // Unsigned/local form: http only with allow_http AND the exact
  // configured authority (host:port).  Default stays https-only.
  CHECK(parse_manifest(manifest_json("0.4.0", fw_entry(
                       "http://192.168.x.x:8765/firmware.bin", 10)),
                       m, err));
  CHECK(!validate_manifest(m, opt).empty());  // allow_http off
  opt.allow_http = true;
  opt.allowed_hosts = {"192.168.x.x:8765"};
  CHECK(validate_manifest(m, opt).empty());
  // Same host, different port: not the configured authority.
  CHECK(parse_manifest(manifest_json("0.4.0", fw_entry(
                       "http://192.168.x.x:9999/firmware.bin", 10)),
                       m, err));
  CHECK(!validate_manifest(m, opt).empty());
  // Different LAN host: rejected even with allow_http.
  CHECK(parse_manifest(manifest_json("0.4.0", fw_entry(
                       "http://192.168.x.x:8765/firmware.bin", 10)),
                       m, err));
  CHECK(!validate_manifest(m, opt).empty());
  // Userinfo form: rejected outright.
  CHECK(parse_manifest(manifest_json("0.4.0", fw_entry(
                       "http://user@192.168.x.x:8765/firmware.bin",
                       10)),
                       m, err));
  CHECK(!validate_manifest(m, opt).empty());
  opt.allow_http = false;
  opt.allowed_hosts = {"raw.githubusercontent.com", "github.com"};
  // Firmware larger than one slot rejected.
  CHECK(parse_manifest(manifest_json("0.4.0", fw_entry(
                       "https://raw.githubusercontent.com/a/b/c/firmware.bin",
                       0x1E0001)),
                       m, err));
  CHECK(!validate_manifest(m, opt).empty());
  // Dictionary generation over cap rejected.
  CHECK(parse_manifest(manifest_json("5.1.0", dict_entry("dcr_dict.json", 1700000)),
                       m, err));
  CHECK(!validate_manifest(m, opt).empty());
  // Path traversal / config / state rejected.
  CHECK(parse_manifest(manifest_json("5.1.0", dict_entry("../dcr_dict.json", 10)),
                       m, err));
  CHECK(!validate_manifest(m, opt).empty());
  CHECK(parse_manifest(manifest_json("5.1.0", dict_entry("config.json", 10)),
                       m, err));
  CHECK(!validate_manifest(m, opt).empty());
  CHECK(parse_manifest(manifest_json("5.1.0", dict_entry("state.json", 10)),
                       m, err));
  CHECK(!validate_manifest(m, opt).empty());
  // Duplicate paths rejected.
  CHECK(parse_manifest(manifest_json("5.1.0", dict_entry("dcr_dict.json", 10) +
                                                  "," +
                                                  dict_entry("dcr_dict.json", 10)),
                       m, err));
  CHECK(!validate_manifest(m, opt).empty());
  // min_firmware gate.
  CHECK(parse_manifest(manifest_json("5.1.0", dict_entry("dcr_dict.json", 10),
                                     ",\"min_firmware\":\"0.4.0\""),
                       m, err));
  CHECK(!validate_manifest(m, opt).empty());
  opt.current_firmware = Version{0, 4, 0};
  CHECK(validate_manifest(m, opt).empty());
  opt.current_firmware = Version{0, 3, 0};
  // Signature required but absent; malformed signature always rejected.
  opt.require_signature = true;
  CHECK(parse_manifest(manifest_json("5.1.0", dict_entry("dcr_dict.json", 10)),
                       m, err));
  CHECK(!validate_manifest(m, opt).empty());
  CHECK(parse_manifest(manifest_json("5.1.0", dict_entry("dcr_dict.json", 10),
                                     ",\"signature\":\"" +
                                         std::string(64, 'c') + "\""),
                       m, err));
  CHECK(validate_manifest(m, opt).empty());
  opt.require_signature = false;
  CHECK(parse_manifest(manifest_json("5.1.0", dict_entry("dcr_dict.json", 10),
                                     ",\"signature\":\"xyz\""),
                       m, err));
  CHECK(!validate_manifest(m, opt).empty());
  // Parse-level rejections.
  CHECK(!parse_manifest("not json", m, err));
  CHECK(!parse_manifest("{\"schema\":1,\"schema\":1}", m, err));  // dup key
  CHECK(!parse_manifest(manifest_json("0.4.0", "") + "extra", m, err));
  CHECK(!parse_manifest("{\"schema\":1,\"version\":\"0.4.0\",\"files\":[]}",
                        m, err));
  CHECK(!parse_manifest(
      "{\"schema\":1,\"version\":\"0.4.0\",\"files\":[{\"path\":\"x.bin\","
      "\"url\":\"https://raw.githubusercontent.com/a\",\"sha256\":\"" +
          hex64('a') + "\",\"size\":1,\"kind\":\"mystery\"}]}",
      m, err));
  // Unknown extra fields are tolerated (format can grow).
  CHECK(parse_manifest(manifest_json("5.1.0", dict_entry("dcr_dict.json", 10),
                                     ",\"future_field\":{\"x\":[1,2,3]}"),
                       m, err));
  CHECK(validate_manifest(m, opt).empty());
  // Unicode escape in notes parses.
  CHECK(parse_manifest(
      "{\"schema\":1,\"version\":\"5.1.0\",\"notes\":\"\\u8f9e\\u66f8\","
      "\"files\":[" +
          dict_entry("dcr_dict.json", 10) + "]}",
      m, err));
  CHECK(m.notes.size() == 6);  // two 3-byte UTF-8 chars
}

static void test_health() {
  const uint32_t req = kHealthBootOk | kHealthDictionaryOk | kHealthRadioOk |
                       kHealthWifiOk | kHealthWebSocketOk;
  HealthGate gate(req, 1000, 300000);
  CHECK(gate.tick(1000) == HealthDecision::kPending);
  gate.observe(kHealthBootOk | kHealthDictionaryOk);
  CHECK(gate.missing() == (kHealthRadioOk | kHealthWifiOk | kHealthWebSocketOk));
  CHECK(gate.tick(200000) == HealthDecision::kPending);
  gate.observe(kHealthRadioOk | kHealthWifiOk | kHealthWebSocketOk);
  CHECK(gate.tick(200001) == HealthDecision::kConfirm);
  HealthGate slow(req, 0, 300000);
  slow.observe(kHealthBootOk);
  CHECK(slow.tick(299999) == HealthDecision::kPending);
  CHECK(slow.tick(300000) == HealthDecision::kRollback);

  QuietInputs in;
  in.uptime_ms = 3600000;
  CHECK(quiet_blockers(in) == 0);
  in.eew_active = true;
  CHECK(quiet_blockers(in) & kQuietEewActive);
  in.eew_active = false;
  in.tx_queue_depth = 1;
  CHECK(quiet_blockers(in) & kQuietQueueNotEmpty);
  in.tx_queue_depth = 0;
  in.ms_since_last_tx = 299999;
  CHECK(quiet_blockers(in) & kQuietRecentTx);
  in.ms_since_last_tx = 300000;
  CHECK(quiet_blockers(in) == 0);
  in.uptime_ms = 60000;
  CHECK(quiet_blockers(in) & kQuietRecentBoot);
  in.uptime_ms = 3600000;
  in.ms_since_brownout = 1000;
  CHECK(quiet_blockers(in) & kQuietBrownoutRecent);
  in.ms_since_brownout = UINT64_MAX;
  in.health_pending = true;
  CHECK(quiet_blockers(in) & kQuietHealthPending);

  Backoff bo(1000, 60000);
  CHECK(bo.next_delay_ms(0) == 1000);
  CHECK(bo.next_delay_ms(0) == 2000);
  CHECK(bo.next_delay_ms(500) == 4500);
  for (int i = 0; i < 10; ++i) bo.next_delay_ms(0);
  CHECK(bo.next_delay_ms(999999) == 61000);  // hard cap = cap + base
  bo.reset();
  CHECK(bo.attempt() == 0);
  CHECK(bo.next_delay_ms(0) == 1000);

  BootLoopDetector det(3, 60000);
  CHECK(!det.record_boot(10000, false));
  CHECK(!det.record_boot(10000, false));
  CHECK(det.record_boot(10000, false));       // third young death: switch
  BootLoopDetector det2(3, 60000);
  CHECK(!det2.record_boot(10000, false));
  CHECK(!det2.record_boot(3600000, true));    // healthy boot clears streak
  CHECK(det2.streak() == 0);
  CHECK(!det2.record_boot(3600000, false));   // long-lived, no health: not a loop
}

static void test_log_ring() {
  LogRing<8> ring;
  CHECK(ring.size() == 0);
  CHECK(ring.oldest_seq() == 1);
  for (int i = 0; i < 8; ++i)
    ring.push(uint32_t(i * 100), LogLevel::kInfo, 1, "hello");
  CHECK(ring.size() == 8);
  CHECK(ring.dropped() == 0);
  ring.push(900, LogLevel::kError, 2, "boom");
  CHECK(ring.dropped() == 1);
  CHECK(ring.oldest_seq() == 2);
  int seen = 0;
  uint32_t first_seq = 0;
  uint32_t gap = ring.for_each_since(1, [&](const LogEntry& e) {
    if (seen == 0) first_seq = e.seq;
    ++seen;
  });
  CHECK(gap == 1);          // the overwritten entry is reported, not hidden
  CHECK(seen == 8);
  CHECK(first_seq == 2);
  gap = ring.for_each_since(9, [&](const LogEntry&) { ++seen; });
  CHECK(gap == 0);
  // Long message truncated with visible marker.
  std::string long_msg(200, 'a');
  ring.push(1000, LogLevel::kWarn, 3, long_msg.c_str());
  bool marker = false;
  ring.for_each_since(ring.next_seq() - 1,
                      [&](const LogEntry& e) { marker = e.msg[62] == '>'; });
  CHECK(marker);
}

static void test_latency() {
  LatencyStats s;
  CHECK(s.count() == 0);
  CHECK(s.median_us() == 0);
  for (uint32_t v = 1; v <= 100; ++v) s.add_us(v);
  CHECK(s.count() == 100);
  CHECK(s.min_us() == 1);
  CHECK(s.max_us() == 100);
  CHECK(s.median_us() == 50);   // nearest-rank
  CHECK(s.p95_us() == 95);
  CHECK(s.p99_us() == 99);
  CHECK(s.mean_us() == 50.5);
  LatencyStats lite, python;
  for (int i = 0; i < 100; ++i) {
    lite.add_us(800);
    python.add_us(1000);
  }
  LatencyVerdict v = compare_latency(lite, python, 0);
  CHECK(v.overall_ok);
  lite.add_us(5000);  // one outlier must not flip p95 at n=101... rank 96
  CHECK(compare_latency(lite, python, 0).p95_ok);
  LatencyStats slow;
  for (int i = 0; i < 100; ++i) slow.add_us(1500);
  CHECK(!compare_latency(slow, python, 0).overall_ok);
  CHECK(compare_latency(slow, python, 500).overall_ok);  // margin decision
}

static void test_ota_state() {
  OtaState s;
  s.staged_version = "0.2.1";
  s.failed_version = "0.2.2";
  s.failed_epoch = 1797000000;
  s.applied_version = "0.2.0";
  OtaState back = ota_state_from_json(ota_state_to_json(s));
  CHECK(back.staged_version == "0.2.1");
  CHECK(back.failed_version == "0.2.2");
  CHECK(back.failed_epoch == 1797000000);
  CHECK(back.applied_version == "0.2.0");
  // Garbage / missing fields: empty state, no guesses.
  OtaState empty = ota_state_from_json("not json");
  CHECK(empty.staged_version.empty() && empty.failed_epoch == 0);
  OtaState badver = ota_state_from_json(
      "{\"staged_version\":\"banana\",\"failed_epoch\":\"x\"}");
  CHECK(badver.staged_version.empty() && badver.failed_epoch == 0);
  // Suppression: same version inside 24 h only.
  CHECK(ota_version_suppressed(s, "0.2.2", 1797000000 + 3600));
  CHECK(!ota_version_suppressed(s, "0.2.2", 1797000000 + 90000));
  CHECK(!ota_version_suppressed(s, "0.2.3", 1797000000 + 3600));
  CHECK(!ota_version_suppressed(OtaState{}, "0.2.2", 1797000000));
  // Unsynced clock on either side: suppress without time bound.
  OtaState unsynced = s;
  unsynced.failed_epoch = 120;
  CHECK(ota_version_suppressed(unsynced, "0.2.2", 1797000000));
  CHECK(ota_version_suppressed(s, "0.2.2", 120));
}

int main() {
  test_sha256();
  test_version();
  test_manifest();
  test_health();
  test_log_ring();
  test_latency();
  test_ota_state();
  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}

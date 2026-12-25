// state_test.cpp -- host tests for src/state/state_store.hpp:
// round-trip of every section, corruption handling, bounds, and
// startup seeding semantics against the real net trackers
// (seeded state produces no sendable diff; an upgrade does).
// Build/run: run_state_test.sh (g++ -std=c++17, ASan/UBSan).
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "JPEQLITE/src/state/state_store.hpp"
#include "jpeq_lite/net_parse.h"
#include "jpeq_lite/weather_state.h"

namespace ss = jpeq_lite::state_store;
using jpeq_lite::AreaObservation;
using jpeq_lite::ParsedRiver;
using jpeq_lite::ParsedTsunami;
using jpeq_lite::ParsedTyphoon;
using jpeq_lite::ParsedVolcano;
using jpeq_lite::RiverTracker;
using jpeq_lite::TsunamiTracker;
using jpeq_lite::TyphoonTracker;
using jpeq_lite::VolcanoTracker;
using jpeq_lite::WeatherStateTable;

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

static ss::PersistedState fullState() {
  ss::PersistedState st;
  st.saved_epoch = 1765620000;
  st.weather_sent = {{131010, {3, 5}}, {270000, {33}}, {10000, {2}}};
  ss::VolcanoPersist v;
  v.code = 503;
  v.name_jp = "阿蘇山";
  v.level = 2;
  v.sent_level = 2;
  v.sent_valid = true;
  v.condition = "継続";
  v.sent_condition = "継続";
  v.warning_type_jp = "噴火警報（火口周辺）";
  v.sent_warning_type_jp = "噴火警報（火口周辺）";
  v.issued_time = "09:30";
  v.updated_epoch = 1765619000;
  st.volcanoes = {v};
  ss::VolcanoPersist v2;  // empty strings exercise %00 escaping
  v2.name_jp = "桜島";
  v2.level = 3;
  v2.sent_level = 0;
  v2.sent_valid = false;
  st.volcanoes.push_back(v2);
  ss::RiverPersist r;
  r.name_jp = "筑後川";
  r.river_code = "8909050001";
  r.pref_jp = "福岡県";
  r.level = 4;
  r.sent_level = 4;
  r.sent_valid = true;
  r.issued_time = "10:15";
  r.updated_epoch = 1765619500;
  st.rivers = {r};
  ss::TyphoonPersist t;
  t.number = "7";
  t.name = "ラン";
  t.class_jp = "台風";
  t.summary_hash = ss::summaryHash("7|ラン|台風|950");
  t.last_seen_epoch = 1765618000;
  t.dissipated = false;
  st.typhoons = {t};
  ss::TyphoonPersist t2;
  t2.number = "";
  t2.name = "熱帯低気圧";
  t2.class_jp = "熱帯低気圧";
  t2.summary_hash = 0x0123456789abcdefULL;
  t2.last_seen_epoch = 1765617000;
  t2.dissipated = true;
  t2.dissipated_epoch = 1765619900;
  st.typhoons.push_back(t2);
  st.tsunami.issue_epoch = 1765616000;
  st.tsunami.event_id = "evt-20261213-001";
  st.tsunami.areas = {{"宮城県", "Warning", 104},
                      {"岩手県", "Advisory", 103}};
  ss::ProcessedHashRing ring;
  ring.recordId("urn:uuid:aaa");
  ring.recordId("urn:uuid:bbb");
  ring.recordId("urn:uuid:aaa");  // duplicate, ignored
  st.processed_hashes = ring.hashes();
  st.memorial_sent_keys = {"2026:memorial-1", "2026:memorial-2"};
  st.scheduled_test_last_slot = "2026-12-13T15";
  st.scheduled_test_last_epoch = 1765610000;
  return st;
}

static void testHashes() {
  CHECK(ss::fnv1a64("") == 14695981039346656037ULL);
  CHECK(ss::fnv1a64("a") == 0xaf63dc4c8601ec8cULL);
  CHECK(ss::crc32("123456789") == 0xCBF43926u);
  CHECK(ss::crc32("") == 0u);
}

static void testRoundTrip() {
  ss::PersistedState st = fullState();
  auto ser = ss::serialize(st);
  CHECK(ser.ok);
  CHECK(!ser.text.empty());
  auto de = ss::deserialize(ser.text);
  CHECK(de.ok);
  CHECK(!de.error);
  const ss::PersistedState& b = de.state;
  CHECK(b.saved_epoch == st.saved_epoch);
  CHECK(b.weather_sent.size() == 3);
  CHECK(b.weather_sent[0].area_code == 131010);
  CHECK(b.weather_sent[0].kind_codes == std::vector<int>({3, 5}));
  CHECK(b.weather_sent[1].kind_codes == std::vector<int>({33}));
  CHECK(b.volcanoes.size() == 2);
  CHECK(b.volcanoes[0].code == 503);
  CHECK(b.volcanoes[0].name_jp == "阿蘇山");
  CHECK(b.volcanoes[0].level == 2 && b.volcanoes[0].sent_level == 2);
  CHECK(b.volcanoes[0].sent_valid);
  CHECK(b.volcanoes[0].condition == "継続");
  CHECK(b.volcanoes[0].warning_type_jp == "噴火警報（火口周辺）");
  CHECK(b.volcanoes[0].issued_time == "09:30");
  CHECK(b.volcanoes[0].updated_epoch == 1765619000);
  CHECK(b.volcanoes[1].name_jp == "桜島");
  CHECK(!b.volcanoes[1].sent_valid);
  CHECK(b.volcanoes[1].condition.empty());
  CHECK(b.volcanoes[1].issued_time.empty());
  CHECK(b.rivers.size() == 1);
  CHECK(b.rivers[0].name_jp == "筑後川");
  CHECK(b.rivers[0].river_code == "8909050001");
  CHECK(b.rivers[0].pref_jp == "福岡県");
  CHECK(b.rivers[0].level == 4 && b.rivers[0].sent_level == 4);
  CHECK(b.typhoons.size() == 2);
  CHECK(b.typhoons[0].number == "7");
  CHECK(b.typhoons[0].summary_hash == st.typhoons[0].summary_hash);
  CHECK(b.typhoons[1].number.empty());
  CHECK(b.typhoons[1].dissipated);
  CHECK(b.typhoons[1].dissipated_epoch == 1765619900);
  CHECK(b.tsunami.issue_epoch == 1765616000);
  CHECK(b.tsunami.event_id == "evt-20261213-001");
  CHECK(b.tsunami.areas.size() == 2);
  CHECK(b.tsunami.areas[0].name_jp == "宮城県");
  CHECK(b.tsunami.areas[0].grade == "Warning");
  CHECK(b.tsunami.areas[0].region_code == 104);
  CHECK(b.processed_hashes == st.processed_hashes);
  CHECK(b.processed_hashes.size() == 2);
  CHECK(b.memorial_sent_keys == st.memorial_sent_keys);
  CHECK(b.scheduled_test_last_slot == "2026-12-13T15");
  CHECK(b.scheduled_test_last_epoch == 1765610000);
  // Idempotent: re-serializing the loaded state is byte-identical.
  auto ser2 = ss::serialize(b);
  CHECK(ser2.ok);
  CHECK(ser2.text == ser.text);

  // Empty state round-trips.
  auto ser_e = ss::serialize(ss::PersistedState{});
  CHECK(ser_e.ok);
  auto de_e = ss::deserialize(ser_e.text);
  CHECK(de_e.ok && de_e.state.empty());

  // Escaping: tab, newline, %, CR inside a memorial key.
  ss::PersistedState esc;
  esc.memorial_sent_keys = {"2026:a\tb\nc%d\re"};
  auto ser_esc = ss::serialize(esc);
  CHECK(ser_esc.ok);
  auto de_esc = ss::deserialize(ser_esc.text);
  CHECK(de_esc.ok);
  CHECK(de_esc.state.memorial_sent_keys == esc.memorial_sent_keys);
}

// Build a file with a valid CRC around arbitrary body lines, to
// prove semantic validation (not just the CRC) rejects defects.
static std::string wrapBody(const std::string& body) {
  std::string out = body;
  char buf[64];
  std::snprintf(buf, sizeof(buf), "crc32\t%08x\t%zu\n", ss::crc32(out),
                out.size());
  out += buf;
  return out;
}
static std::string bodyHead() {
  return "JPEQLITE-STATE\t1\nsaved\t100\n";
}

static void expectCorrupt(const std::string& text) {
  auto de = ss::deserialize(text);
  CHECK(!de.ok);
  CHECK(de.error);
  CHECK(de.state.empty());
  CHECK(!de.error_message.empty());
}

static void testCorruption() {
  auto ser = ss::serialize(fullState());
  CHECK(ser.ok);
  expectCorrupt("");
  expectCorrupt("garbage\n");
  expectCorrupt(ser.text.substr(0, ser.text.size() - 1));  // no final LF
  expectCorrupt(ser.text.substr(0, ser.text.size() / 2));  // truncated
  {  // flipped byte in the body
    std::string t = ser.text;
    t[30] = (t[30] == '0') ? '1' : '0';
    expectCorrupt(t);
  }
  {  // flipped byte in the CRC trailer
    std::string t = ser.text;
    std::size_t p = t.rfind("crc32\t");
    CHECK(p != std::string::npos);
    t[p + 6] = (t[p + 6] == '0') ? '1' : '0';
    expectCorrupt(t);
  }
  expectCorrupt(std::string(ss::kMaxSerializedBytes + 1, 'x'));
  expectCorrupt(std::string("JPEQLITE-STATE\t1\nsaved\t1\nend\n"
                            "crc32\t00000000\t999\n"));
  // Semantic defects under a valid CRC.
  expectCorrupt(wrapBody("JPEQLITE-STATE\t2\nsaved\t1\nend\n"));  // version
  expectCorrupt(wrapBody("OTHER\t1\nsaved\t1\nend\n"));           // magic
  expectCorrupt(wrapBody(bodyHead() + "Z\t1\nend\n"));            // tag
  expectCorrupt(wrapBody(bodyHead() + "W\t131010\t3\nW\t131010\t5\n"
                                      "end\n"));  // duplicate area
  expectCorrupt(wrapBody(bodyHead() + "W\t131010\t100\nend\n"));  // kind
  expectCorrupt(wrapBody(bodyHead() + "W\t0\t3\nend\n"));         // area
  expectCorrupt(wrapBody(bodyHead() +
                         "V\t503\t9\t2\t1\t100\t阿蘇山\t継続\t継続\t"
                         "噴火警報\t噴火警報\t09:30\nend\n"));  // level 9
  expectCorrupt(wrapBody(bodyHead() + "A\t104\tWarning\t宮城県\n"
                                      "end\n"));  // A without S
  expectCorrupt(wrapBody(bodyHead() + "S\t100\tevt\n"
                                      "A\t104\tWarn1ng\t宮城県\n"
                                      "end\n"));  // grade charset
  expectCorrupt(wrapBody(bodyHead() + "P\txyz\nend\n"));  // bad hex
  expectCorrupt(wrapBody(bodyHead() + "M\t2026:a\nM\t2026:a\n"
                                      "end\n"));  // duplicate memorial
  expectCorrupt(wrapBody(bodyHead() + "X\t2026-12-13T15\t100\n"
                                      "X\t2026-12-13T18\t200\n"
                                      "end\n"));  // duplicate scheduled
  {  // weather areas over cap
    std::string body = bodyHead();
    for (int i = 0; i < 161; ++i) {
      char line[32];
      std::snprintf(line, sizeof(line), "W\t%d\t3\n", 100000 + i);
      body += line;
    }
    body += "end\n";
    expectCorrupt(wrapBody(body));
  }
  {  // NUL byte inside a field
    std::string body = bodyHead() + "M\t2026:a";
    body += '\0';
    body += "b\nend\n";
    expectCorrupt(wrapBody(body));
  }
  // Processed lines over the ring cap normalise to the newest 512.
  {
    std::string body = bodyHead();
    for (int i = 0; i < 600; ++i) {
      char line[32];
      std::snprintf(line, sizeof(line), "P\t%016x\n", i);
      body += line;
    }
    body += "end\n";
    auto de = ss::deserialize(wrapBody(body));
    CHECK(de.ok);
    CHECK(de.state.processed_hashes.size() == ss::kProcessedCap);
    CHECK(de.state.processed_hashes.front() == 88);  // 600 - 512
    CHECK(de.state.processed_hashes.back() == 599);
  }
}

static void testBoundsSerialize() {
  {  // 161 weather areas
    ss::PersistedState st;
    for (int i = 0; i < 161; ++i)
      st.weather_sent.push_back({static_cast<uint32_t>(100000 + i), {3}});
    CHECK(!ss::serialize(st).ok);
  }
  {  // kind code out of range
    ss::PersistedState st;
    st.weather_sent = {{131010, {100}}};
    CHECK(!ss::serialize(st).ok);
  }
  {  // 17 kinds in one area
    ss::PersistedState st;
    ss::WeatherSentArea a;
    a.area_code = 131010;
    for (int i = 0; i < 17; ++i) a.kind_codes.push_back(i);
    st.weather_sent = {a};
    CHECK(!ss::serialize(st).ok);
  }
  {  // duplicate volcano name
    ss::PersistedState st;
    ss::VolcanoPersist v;
    v.name_jp = "阿蘇山";
    st.volcanoes = {v, v};
    CHECK(!ss::serialize(st).ok);
  }
  {  // over-long name
    ss::PersistedState st;
    ss::VolcanoPersist v;
    v.name_jp = std::string(ss::kMaxNameBytes + 1, 'x');
    st.volcanoes = {v};
    CHECK(!ss::serialize(st).ok);
  }
  {  // control character in a string
    ss::PersistedState st;
    st.memorial_sent_keys = {std::string("2026:a\x01" "b")};
    CHECK(!ss::serialize(st).ok);
  }
  {  // processed ring keeps newest 512, memorial newest 256
    ss::PersistedState st;
    for (uint64_t i = 0; i < 600; ++i) st.processed_hashes.push_back(i);
    for (int i = 0; i < 300; ++i)
      st.memorial_sent_keys.push_back("2026:m" + std::to_string(i));
    auto ser = ss::serialize(st);
    CHECK(ser.ok);
    auto de = ss::deserialize(ser.text);
    CHECK(de.ok);
    CHECK(de.state.processed_hashes.size() == 512);
    CHECK(de.state.processed_hashes.front() == 88);
    CHECK(de.state.memorial_sent_keys.size() == 256);
    CHECK(de.state.memorial_sent_keys.front() == "2026:m44");
  }
  {  // weather area with no kinds is omitted, kinds sorted/deduped
    ss::PersistedState st;
    st.weather_sent = {{131010, {}}, {270000, {5, 3, 5}}};
    auto ser = ss::serialize(st);
    CHECK(ser.ok);
    auto de = ss::deserialize(ser.text);
    CHECK(de.ok);
    CHECK(de.state.weather_sent.size() == 1);
    CHECK(de.state.weather_sent[0].kind_codes ==
          std::vector<int>({3, 5}));
  }
}

static void testRingAndHelpers() {
  ss::ProcessedHashRing ring(4);
  CHECK(ring.recordId("a"));
  CHECK(!ring.recordId("a"));
  CHECK(ring.containsId("a"));
  ring.recordId("b");
  ring.recordId("c");
  ring.recordId("d");
  ring.recordId("e");  // evicts "a"
  CHECK(!ring.containsId("a"));
  CHECK(ring.containsId("e"));
  CHECK(ring.size() == 4);
  auto hashes = ring.hashes();  // oldest first: b c d e
  CHECK(hashes.size() == 4);
  CHECK(hashes[0] == ss::fnv1a64("b"));
  CHECK(hashes[3] == ss::fnv1a64("e"));
  ss::ProcessedHashRing ring2(4);
  ring2.load(hashes);
  CHECK(ring2.hashes() == hashes);
  CHECK(ring2.containsId("c"));

  ss::PersistedState st;
  CHECK(ss::markMemorialSent(st, "2026:x"));
  CHECK(!ss::markMemorialSent(st, "2026:x"));
  CHECK(ss::memorialAlreadySent(st, "2026:x"));
  CHECK(!ss::memorialAlreadySent(st, "2027:x"));  // next year sends
  CHECK(!ss::scheduledTestAlreadySent(st, "2026-12-13T15"));
  ss::markScheduledTestSent(st, "2026-12-13T15", 100);
  CHECK(ss::scheduledTestAlreadySent(st, "2026-12-13T15"));
  CHECK(!ss::scheduledTestAlreadySent(st, "2026-12-13T18"));
}

static void testSuppression() {
  ss::StartupSuppression sup;
  CHECK(sup.suppressed(0));  // before begin: held
  sup.begin(1000);
  CHECK(sup.suppressed(1000));
  CHECK(sup.suppressed(1000 + 119999));
  CHECK(!sup.suppressed(1000 + 120000));
  CHECK(!sup.suppressed(1000 + 600000));
  CHECK(sup.remainingMs(1000) == 120000);
  CHECK(sup.remainingMs(1000 + 120000) == 0);
  // millis() wraparound.
  ss::StartupSuppression wrap;
  uint32_t start = 0xFFFFFFFFu - 1000;
  wrap.begin(start);
  CHECK(wrap.suppressed(start + 5000));    // wraps past 2^32
  CHECK(!wrap.suppressed(start + 120000));
}

static void testPrimeAndDiff() {
  ss::PersistedState first;
  first.weather_sent = {{131010, {5, 3}}};
  ss::VolcanoPersist v;
  v.name_jp = "阿蘇山";
  v.level = 2;
  v.condition = "継続";
  first.volcanoes = {v};
  ss::RiverPersist r;
  r.name_jp = "筑後川";
  r.river_code = "8909050001";
  r.level = 4;
  first.rivers = {r};
  ss::PersistedState seeded = ss::seedFromFirstFetch(first);
  CHECK(seeded.volcanoes[0].sent_valid);
  CHECK(seeded.volcanoes[0].sent_level == 2);
  CHECK(seeded.rivers[0].sent_valid);
  CHECK(seeded.rivers[0].sent_level == 4);
  // Same fetch: no sendable diff.
  CHECK(ss::weatherChangedAreas(seeded, {{131010, {3, 5}}}).empty());
  CHECK(!ss::volcanoWouldSend(seeded, "阿蘇山", 2, "継続"));
  CHECK(!ss::riverWouldSend(seeded, "筑後川", "8909050001", 4));
  // Upgrade: sendable.
  CHECK(ss::weatherChangedAreas(seeded, {{131010, {33}}}).size() == 1);
  CHECK(ss::weatherChangedAreas(seeded, {{270000, {3}}}).size() == 1);
  CHECK(ss::volcanoWouldSend(seeded, "阿蘇山", 3, "引上げ"));
  CHECK(ss::riverWouldSend(seeded, "筑後川", "8909050001", 5));
  // Lift from the seeded level: sendable as a lifted notice.
  CHECK(ss::volcanoWouldSend(seeded, "阿蘇山", 1, "解除"));
  CHECK(ss::riverWouldSend(seeded, "筑後川", "8909050001", 2));
  // Cleared weather area is not a sendable change (lifted path).
  CHECK(ss::weatherChangedAreas(seeded, {{131010, {}}}).empty());
  // Level-1 volcano seeding does not mark a sent snapshot.
  ss::PersistedState calm;
  ss::VolcanoPersist cv;
  cv.name_jp = "富士山";
  cv.level = 1;
  calm.volcanoes = {cv};
  ss::PersistedState calm_seeded = ss::seedFromFirstFetch(calm);
  CHECK(!calm_seeded.volcanoes[0].sent_valid);
  CHECK(ss::volcanoWouldSend(calm_seeded, "富士山", 2, "引上げ"));
  CHECK(!ss::volcanoWouldSend(calm_seeded, "富士山", 1, "解除"));
}

// Seeding semantics against the real trackers.
static void testTrackerSeeding() {
  const int64_t now = 1765620000;
  {  // weather
    WeatherStateTable table;
    AreaObservation obs;
    obs.areaCode = 131010;
    obs.kindCodes = {3, 10};  // warning + advisory
    obs.reportEpoch = now;
    ss::seedWeatherFirstFetch(table, std::vector<AreaObservation>{obs},
                              now);
    CHECK(table.collectSendable(now).empty());
    table.apply({obs}, now + 60);  // same fetch again
    CHECK(table.collectSendable(now + 60).empty());
    AreaObservation up = obs;
    up.kindCodes = {33, 10};  // upgrade to special warning
    table.apply({up}, now + 120);
    auto changes = table.collectSendable(now + 120);
    CHECK(changes.size() == 1);
    CHECK(changes[0].areaCode == 131010);
    CHECK(changes[0].upgrade);
  }
  {  // volcano: level 2 seeded, retained for DM, not broadcast
    VolcanoTracker tracker;
    ParsedVolcano aso;
    aso.volcano_name_jp = "阿蘇山";
    aso.volcano_code = 503;
    aso.level = 2;
    aso.condition = "継続";
    aso.warning_type_jp = "噴火警報（火口周辺）";
    aso.report_time = "09:30";
    ParsedVolcano fuji;
    fuji.volcano_name_jp = "富士山";
    fuji.level = 1;
    fuji.condition = "継続";
    std::size_t retained = ss::seedVolcanoFirstFetch(
        tracker, std::vector<ParsedVolcano>{aso, fuji}, now);
    CHECK(retained == 1);  // only level >= 2
    auto snaps = tracker.snapshots();  // DM material
    CHECK(snaps.size() == 2);
    bool aso_kept = false;
    for (const auto& s : snaps)
      if (s.volcano_name_jp == "阿蘇山" && s.level == 2) aso_kept = true;
    CHECK(aso_kept);
    CHECK(!tracker.apply(aso, now + 60).has_value());  // repeat: silent
    ParsedVolcano up = aso;
    up.level = 3;
    up.condition = "引上げ";
    up.last_level = 2;
    auto outcome = tracker.apply(up, now + 120);
    CHECK(outcome.has_value());
    CHECK(outcome->report.has_value());
    CHECK(outcome->report->level == 3);
  }
  {  // river
    RiverTracker tracker;
    ParsedRiver river;
    river.river_name_jp = "筑後川";
    river.river_code = "8909050001";
    river.level = 4;
    river.report_time = "10:15";
    std::size_t retained = ss::seedRiverFirstFetch(
        tracker, std::vector<ParsedRiver>{river}, now);
    CHECK(retained == 1);
    CHECK(tracker.snapshots().size() == 1);
    CHECK(!tracker.apply(river, now + 60).has_value());
    ParsedRiver up = river;
    up.level = 5;
    auto outcome = tracker.apply(up, now + 120);
    CHECK(outcome.has_value() && outcome->report.has_value());
  }
  {  // typhoon
    TyphoonTracker tracker;
    ParsedTyphoon ty;
    ty.report.number = "7";
    ty.report.name = "ラン";
    ty.report.pressure_hpa = "950";
    ty.typhoon_class_jp = "台風";
    ty.analysis_epoch = now;
    ss::seedTyphoonFirstFetch(tracker, std::vector<ParsedTyphoon>{ty},
                              now);
    CHECK(tracker.snapshots().size() == 1);
    CHECK(tracker.apply({ty}, now + 3600).empty());  // same summary
    ParsedTyphoon changed = ty;
    changed.report.pressure_hpa = "935";
    changed.analysis_epoch = now + 10800;
    auto out = tracker.apply({changed}, now + 10800);
    CHECK(out.size() == 1);
  }
  {  // tsunami
    TsunamiTracker tracker;
    ParsedTsunami tsu;
    tsu.event_id = "evt-1";
    jpeq_lite::TsunamiArea area;
    area.name_jp = "宮城県";
    area.grade = "Warning";
    tsu.areas = {area};
    tsu.area_codes = {104};
    CHECK(ss::seedTsunamiFirstFetch(tracker, tsu, now));
    CHECK(tracker.active());
    CHECK(tracker.grades().size() == 1);
    CHECK(!tracker.apply(tsu, now + 60, std::nullopt).has_value());
    ParsedTsunami up = tsu;
    up.areas[0].grade = "MajorWarning";
    auto outcome = tracker.apply(up, now + 120, std::nullopt);
    CHECK(outcome.has_value());
  }
}

static void testStartupSendAndRestartSilence() {
  const int64_t now = 1765620000;
  // Weather, no restored state: an in-force warning applied on
  // the first cycle is sendable (not seeded away), and the sent
  // snapshot taken for persistence is exactly what was sent.
  {
    WeatherStateTable table;
    AreaObservation obs;
    obs.areaCode = 131010;
    obs.kindCodes = {3, 10};
    obs.reportEpoch = now;
    table.apply({obs}, now);
    auto changes = table.collectSendable(now);
    CHECK(changes.size() == 1);
    CHECK(changes[0].areaCode == 131010);
    auto snap = table.sentSnapshot();
    CHECK(snap.size() == 1);
    CHECK(snap[0].first == 131010);
    CHECK(snap[0].second == std::vector<int>{3});
    // Restart with that snapshot restored: same observation is
    // silent, so a restart does not re-broadcast every warning.
    WeatherStateTable restarted;
    restarted.restoreSentSnapshot(snap[0].first, snap[0].second,
                                  now);
    // First observation after restart is applied, not seeded:
    // unchanged warning (advisory included) stays silent.
    restarted.apply({obs}, now + 60);
    CHECK(restarted.collectSendable(now + 60).empty());
    // A kind added while down is in the first observation of
    // another restart and sends (seeding it would lose it).
    WeatherStateTable added_restart;
    added_restart.restoreSentSnapshot(131010, {3}, now);
    AreaObservation added = obs;
    added.kindCodes = {3, 5, 10};
    added.reportEpoch = now + 180;
    added_restart.apply({added}, now + 180);
    auto added_changes = added_restart.collectSendable(now + 180);
    CHECK(added_changes.size() == 1);
    // A warning lifted while down produces a lifted entry, not
    // silence: restore, then observe the area with no warning.
    WeatherStateTable lifted;
    lifted.restoreSentSnapshot(131010, {3}, now);
    AreaObservation clear;
    clear.areaCode = 131010;
    clear.kindCodes = {10};
    clear.reportEpoch = now + 240;
    lifted.apply({clear}, now + 240);
    CHECK(lifted.collectSendable(now + 240).empty());
    auto lifted_entries = lifted.collectLifted(now + 300, 0);
    CHECK(lifted_entries.size() == 1);
    CHECK(lifted_entries[0].first == 131010);
    CHECK(lifted_entries[0].second.size() == 1);
    CHECK(lifted_entries[0].second[0].code == 3);
  }
  // Volcano/river, no restored state: first apply broadcasts.
  // With the sent snapshot restored (seed + restoreSent, the
  // sketch's restore path), the same report is silent.
  {
    ParsedVolcano aso;
    aso.volcano_name_jp = "阿蘇山";
    aso.volcano_code = 503;
    aso.level = 2;
    aso.condition = "継続";
    aso.warning_type_jp = "噴火警報（火口周辺）";
    aso.report_time = "09:30";
    VolcanoTracker fresh;
    auto first = fresh.apply(aso, now);
    CHECK(first.has_value() && first->report.has_value());
    CHECK(!fresh.apply(aso, now + 60).has_value());
    VolcanoTracker restarted;
    restarted.seed(aso, now);
    restarted.restoreSent(aso.volcano_name_jp, true, 2, "継続",
                          aso.warning_type_jp);
    CHECK(!restarted.apply(aso, now + 120).has_value());
    ParsedVolcano up = aso;
    up.level = 3;
    up.condition = "引上げ";
    up.last_level = 2;
    auto raised = restarted.apply(up, now + 180);
    CHECK(raised.has_value() && raised->report.has_value());
  }
  {
    ParsedRiver river;
    river.river_name_jp = "筑後川";
    river.river_code = "8909050001";
    river.level = 4;
    river.report_time = "10:15";
    RiverTracker fresh;
    auto first = fresh.apply(river, now);
    CHECK(first.has_value() && first->report.has_value());
    CHECK(!fresh.apply(river, now + 60).has_value());
    RiverTracker restarted;
    restarted.seed(river, now);
    restarted.restoreSent(river.river_name_jp, river.river_code,
                          true, 4);
    CHECK(!restarted.apply(river, now + 120).has_value());
    ParsedRiver up = river;
    up.level = 5;
    auto raised = restarted.apply(up, now + 180);
    CHECK(raised.has_value() && raised->report.has_value());
  }
}

int main() {
  testHashes();
  testRoundTrip();
  testCorruption();
  testBoundsSerialize();
  testRingAndHelpers();
  testSuppression();
  testPrimeAndDiff();
  testTrackerSeeding();
  testStartupSendAndRestartSilence();
  std::printf("state_test: %d checks, %d failures\n", g_checks,
              g_failures);
  return g_failures == 0 ? 0 : 1;
}

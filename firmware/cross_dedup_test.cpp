// cross_dedup_test.cpp -- cross-path (satellite vs network)
// duplicate suppression, end to end through Pipeline with the real
// parsers (net_parse) and synthetic satellite frames in the real
// MT43 layouts.  YNGMT's requirements (2026-12-13):
//   1. upgrade AND downgrade (incl. back to a previous level) send
//   2. whichever path arrives first is adopted and sent
//   3. the later copy of the same report is never sent
// Build & run: firmware/run_cross_dedup_test.sh
// Arguments: <dcr_dict.bin> <jpeq_dict.bin>

#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

#include "dcr_link.hpp"
#include "jpeq_lite/dictionary.hpp"
#include "jpeq_lite/net_parse.h"
#include "pipeline.hpp"

static int g_pass = 0, g_fail = 0;
#define CHECK(cond)                                                     \
  do {                                                                  \
    if (cond) { ++g_pass; } else {                                      \
      ++g_fail;                                                         \
      std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);       \
    }                                                                   \
  } while (0)

using namespace jpeq_lite;
using namespace jpeq_lite_integration;

static std::vector<uint8_t> read_file(const char* path) {
  std::ifstream in(path, std::ios::binary);
  return std::vector<uint8_t>(std::istreambuf_iterator<char>(in),
                              std::istreambuf_iterator<char>());
}

struct Builder {
  std::array<uint8_t, 32> b{};
  Builder& put(int start, int width, uint64_t v) {
    for (int i = 0; i < width; ++i)
      if ((v >> (width - 1 - i)) & 1u)
        b[(start + i) / 8] |= static_cast<uint8_t>(0x80 >> ((start + i) % 8));
    return *this;
  }
  std::string hex63() const {
    static const char* H = "0123456789ABCDEF";
    std::string s;
    for (int i = 0; i < 31; ++i) { s += H[b[i] >> 4]; s += H[b[i] & 15]; }
    s += H[(b[31] >> 4) & 0xC];
    return s;
  }
};

static dcr::Frame frame_of(const Builder& bd, uint32_t seq, int64_t epoch) {
  char head[96];
  std::snprintf(head, sizeof(head), "DCR1,1,%u,%lld,%d,%d,%X,",
                seq, (long long)epoch, 56, 43, 0);
  std::string body = std::string(head) + bd.hex63();
  char cs[8];
  std::snprintf(cs, sizeof(cs), "*%04X",
                dcr::crc16Ccitt(body.data(), body.size()));
  dcr::Frame f;
  dcr::parseLine("$" + body + cs, f);
  return f;
}

static Builder mt43(int rc, int dc, int mo, int d, int h, int mi, int it) {
  Builder bd;
  bd.put(0, 8, 0x9A).put(8, 6, 43).put(14, 3, rc).put(17, 4, dc)
    .put(21, 4, mo).put(25, 5, d).put(30, 5, h).put(35, 6, mi)
    .put(41, 2, it).put(214, 6, 1);
  return bd;
}

// Dc1 EEW: origin 12/8 05:09 UTC, ep340, ma61, ul7 (5+).
static dcr::Frame eew_frame(int ma, int ul, int it, uint32_t seq,
                            int64_t epoch, int ot_minute = 9) {
  Builder bd = mt43(1, 1, 12, 8, 5, 10, it);
  bd.put(80, 5, 8).put(85, 5, 5).put(90, 6, ot_minute)
    .put(96, 9, 40).put(105, 7, ma).put(112, 10, 340)
    .put(122, 4, 0).put(126, 4, ul);
  return frame_of(bd, seq, epoch);
}
// Dc2 hypocenter: origin 12/8 05:09 UTC.
static dcr::Frame eq_hypo_frame(int ep, int ma, int it, uint32_t seq,
                                int64_t epoch) {
  Builder bd = mt43(2, 2, 12, 8, 5, 15, it);
  bd.put(80, 5, 8).put(85, 5, 5).put(90, 6, 9)
    .put(96, 9, 40).put(105, 7, ma).put(112, 10, ep);
  return frame_of(bd, seq, epoch);
}
// Dc3 intensity: origin 12/8 05:09 UTC, best es at Chiba (12).
static dcr::Frame eq_int_frame(int es, int it, uint32_t seq,
                               int64_t epoch) {
  Builder bd = mt43(2, 3, 12, 8, 5, 15, it);
  bd.put(53, 5, 8).put(58, 5, 5).put(63, 6, 9);
  bd.put(69, 3, es).put(72, 6, 12);
  return frame_of(bd, seq, epoch);
}
// Dc5 tsunami: dw + region codes.
static dcr::Frame tsunami_frame(int dw, std::vector<int> regions, int it,
                                uint32_t seq, int64_t epoch) {
  Builder bd = mt43(2, 5, 12, 8, 5, 20, it);
  bd.put(80, 4, dw);
  for (std::size_t i = 0; i < regions.size() && i < 5; ++i)
    bd.put(100 + 26 * static_cast<int>(i), 10, regions[i]);
  return frame_of(bd, seq, epoch);
}
// Dc8 volcano Aso 503, event 12/8 05:10 UTC.
static dcr::Frame volcano_frame(int dw, int it, uint32_t seq,
                                int64_t epoch) {
  Builder bd = mt43(2, 8, 12, 8, 5, 10, it);
  bd.put(53, 5, 8).put(58, 5, 5).put(63, 6, 10)
    .put(69, 7, dw).put(76, 12, 503)
    .put(88, 23, 4321400).put(111, 23, 4342800).put(134, 23, 4343300);
  return frame_of(bd, seq, epoch);
}
// Dc11 river: (lv, pl) sites.
static dcr::Frame river_frame(
    std::vector<std::pair<int, int64_t>> sites, int it, uint32_t seq,
    int64_t epoch) {
  Builder bd = mt43(2, 11, 9, 1, 1, 0, it);
  for (std::size_t i = 0; i < sites.size() && i < 3; ++i) {
    int base = 53 + 44 * static_cast<int>(i);
    bd.put(base, 4, sites[i].first);
    bd.put(base + 4, 20, static_cast<uint64_t>(sites[i].second) >> 20);
    bd.put(base + 24, 20, static_cast<uint64_t>(sites[i].second) & 0xFFFFF);
  }
  return frame_of(bd, seq, epoch);
}
// Dc12 typhoon No.7, base 9/1 00:00 UTC, dt1.
static dcr::Frame typhoon_frame(int bt_day, int bt_hour, uint32_t seq,
                                int64_t epoch, int dt = 1, int du = 0) {
  Builder bd = mt43(2, 12, 9, 1, 0, 30, 0);
  bd.put(53, 5, bt_day).put(58, 5, bt_hour).put(63, 6, 0)
    .put(69, 3, dt).put(80, 7, du).put(87, 7, 7).put(143, 11, 960);
  return frame_of(bd, seq, epoch);
}

static std::string vfvo50(const char* condition, int kind, int last_kind) {
  std::string xml =
      "<Report><Control><Status>通常</Status></Control>"
      "<Head><Title>噴火警報（火口周辺）</Title>"
      "<ReportDateTime>2026-12-08T14:15:00+09:00</ReportDateTime>"
      "<EventID>vol-1</EventID><InfoType>発表</InfoType></Head><Body>"
      "<VolcanoInfo type=\"噴火警報・予報（対象火山）\"><Item>"
      "<Kind><Name>噴火警報（火口周辺）</Name><Condition>";
  xml += condition;
  xml += "</Condition><Code>" + std::to_string(kind) + "</Code></Kind>";
  if (last_kind > 0)
    xml += "<LastKind><Code>" + std::to_string(last_kind) +
           "</Code></LastKind>";
  xml += "<Areas><Area><Name>阿蘇山</Name><Code>503</Code></Area></Areas>"
         "</Item></VolcanoInfo></Body></Report>";
  return xml;
}

static std::string vxko(int kind) {
  std::string xml =
      "<Report><Control><Status>通常</Status></Control>"
      "<Head><Title>天塩川洪水警報</Title>"
      "<ReportDateTime>2026-09-01T10:00:00+09:00</ReportDateTime>"
      "<EventID>river-1</EventID><InfoType>発表</InfoType></Head><Body>"
      "<Information type=\"指定河川洪水予報（予報区域）\"><Item>"
      "<Kind><Code>" + std::to_string(kind) + "</Code></Kind>"
      "<Areas><Area><Name>天塩川</Name>"
      "<Code>810101000100</Code></Area></Areas></Item></Information>"
      "<Information type=\"指定河川洪水予報（府県予報区等）\"><Item>"
      "<Areas><Area><Name>北海道</Name><Code>01</Code></Area></Areas>"
      "</Item></Information></Body></Report>";
  return xml;
}

static std::string vptw(const char* typhoon_class, const char* analysis) {
  std::string xml =
      "<Report><Control><Status>通常</Status></Control>"
      "<Head><Title>台風解析・予報情報</Title>"
      "<ReportDateTime>2026-09-01T12:00:00+09:00</ReportDateTime>"
      "<EventID>ty-1</EventID><InfoType>発表</InfoType></Head><Body>"
      "<MeteorologicalInfos><MeteorologicalInfo>"
      "<DateTime type=\"実況\">";
  xml += analysis;
  xml += "</DateTime><Item><Kind><Property><Type>呼称</Type>"
         "<TyphoonNamePart><Name>TEST</Name><Number>7</Number>"
         "</TyphoonNamePart></Property></Kind></Item>"
         "<Item><Kind><Property><Type>階級</Type><ClassPart>"
         "<TyphoonClass>";
  xml += typhoon_class;
  xml += "</TyphoonClass></ClassPart></Property></Kind></Item>"
         "<Item><Kind><Property><Type>中心</Type><CenterPart>"
         "<Coordinate type=\"中心位置（度）\">+25.0+130.0/</Coordinate>"
         "<Pressure unit=\"hPa\">960</Pressure>"
         "</CenterPart></Property></Kind></Item>"
         "</MeteorologicalInfo></MeteorologicalInfos></Body></Report>";
  return xml;
}

static const char* kEq551 = R"JSON({
  "code": 551, "_id": "eq-1",
  "earthquake": {"time": "2026/12/08 14:09:00", "maxScale": 50,
    "domesticTsunami": "None",
    "hypocenter": {"name": "千葉県北東部", "magnitude": 6.1,
                   "depth": 40, "latitude": 35.6, "longitude": 140.1}},
  "points": [{"pref": "千葉県", "addr": "千葉市", "scale": 50}]
})JSON";

int main(int argc, char** argv) {
  if (argc < 3) {
    std::printf("usage: cross_dedup_test <dcr_dict.bin> <jpeq_dict.bin>\n");
    return 2;
  }
  auto dcr_bytes = read_file(argv[1]);
  auto jpeq_bytes = read_file(argv[2]);
  Dictionary dcr_dict, jpeq_dict;
  std::string err;
  CHECK(dcr_dict.load(dcr_bytes.data(), dcr_bytes.size(), true, &err));
  CHECK(jpeq_dict.load(jpeq_bytes.data(), jpeq_bytes.size(), true, &err));
  RenderOptions opt;
  const int64_t kT0 = *parseIso8601ToEpoch("2026-12-08T05:10:00Z");
  auto drain = [](Pipeline& pipe) {
    int n = 0;
    while (pipe.pop()) ++n;
    return n;
  };

  // ===== EEW: both orders, follow-up change, cancellation =====
  {
    Pipeline pipe(&dcr_dict, &jpeq_dict);
    EewEvent ev;
    ev.code = 562;
    ev.eventId = "eew-1";
    ev.serial = 1;
    ev.hypocenterName = "千葉県北東部";
    ev.magnitude = 6.1;
    ev.maxScale = 50;
    ev.originTimeKey = "2026/12/08 14:09:00";
    ev.originTimeDisplay = "2026/12/08 14:09";
    CHECK(pipe.offer_network_eew(ev, opt, kT0) == OfferResult::kQueued);
    drain(pipe);
    // Satellite copy of the same EEW (ep340 ma61 ul8=5+): suppressed.
    CHECK(pipe.offer_satellite_frame(eew_frame(61, 7, 0, 1, kT0 + 5),
                                     kT0 + 5) ==
          OfferResult::kSuppressedArbiter);
    // Revised magnitude from satellite: sends.
    CHECK(pipe.offer_satellite_frame(eew_frame(65, 7, 0, 2, kT0 + 30),
                                     kT0 + 30) == OfferResult::kQueued);
    drain(pipe);
    // Network cancellation: sends once, duplicate suppressed.
    ev.isCancel = true;
    ev.serial = 2;
    CHECK(pipe.offer_network_eew(ev, opt, kT0 + 60) ==
          OfferResult::kQueued);
    drain(pipe);
    CHECK(pipe.offer_network_eew(ev, opt, kT0 + 90) ==
          OfferResult::kSuppressedArbiter);
  }
  {
    Pipeline pipe(&dcr_dict, &jpeq_dict);
    CHECK(pipe.offer_satellite_frame(eew_frame(61, 7, 0, 1, kT0), kT0) ==
          OfferResult::kQueued);
    drain(pipe);
    EewEvent ev;
    ev.code = 562;
    ev.eventId = "eew-1";
    ev.serial = 1;
    ev.hypocenterName = "千葉県北東部";
    ev.magnitude = 6.1;
    ev.maxScale = 50;
    ev.originTimeKey = "2026/12/08 14:09:00";
    CHECK(pipe.offer_network_eew(ev, opt, kT0 + 5) ==
          OfferResult::kSuppressedArbiter);
    // Satellite cancellation sends; network copy of it suppressed
    // via the remembered eventId subject.
    CHECK(pipe.offer_satellite_frame(eew_frame(61, 7, 2, 2, kT0 + 60),
                                     kT0 + 60) == OfferResult::kQueued);
    drain(pipe);
    ev.isCancel = true;
    ev.originTimeKey.clear();
    CHECK(pipe.offer_network_eew(ev, opt, kT0 + 90) ==
          OfferResult::kSuppressedArbiter);
  }

  // ===== EQ: network first suppresses Dc2+Dc3; satellite first
  // suppresses network; distinct same-minute quake flows =====
  {
    Pipeline pipe(&dcr_dict, &jpeq_dict);
    auto parsed = parseP2pQuakeEq(kEq551);
    CHECK(parsed.has_value());
    CHECK(pipe.offer_network_message(
              pipe.net_renderer().renderEq(parsed->report, opt), kT0) ==
          OfferResult::kQueued);
    drain(pipe);
    CHECK(pipe.offer_satellite_frame(eq_hypo_frame(340, 61, 0, 1, kT0 + 60),
                                     kT0 + 60) ==
          OfferResult::kSuppressedArbiter);
    CHECK(pipe.offer_satellite_frame(eq_int_frame(4, 0, 2, kT0 + 70),
                                     kT0 + 70) ==
          OfferResult::kSuppressedArbiter);
    // Distinct quake, same origin minute, different epicenter:
    // hypocenter flows (its Dc3 intensity facet is the same minute
    // and scale, so only the hypocenter is new information).
    CHECK(pipe.offer_satellite_frame(eq_hypo_frame(906, 55, 0, 3, kT0 + 80),
                                     kT0 + 80) == OfferResult::kQueued);
    drain(pipe);
    // Correction with changed magnitude flows; its repeat does not.
    CHECK(pipe.offer_satellite_frame(eq_hypo_frame(340, 63, 1, 4, kT0 + 300),
                                     kT0 + 300) == OfferResult::kQueued);
    drain(pipe);
    CHECK(pipe.offer_satellite_frame(eq_hypo_frame(340, 63, 1, 5, kT0 + 360),
                                     kT0 + 360) != OfferResult::kQueued);
  }
  {
    Pipeline pipe(&dcr_dict, &jpeq_dict);
    CHECK(pipe.offer_satellite_frame(eq_hypo_frame(340, 61, 0, 1, kT0),
                                     kT0) == OfferResult::kQueued);
    drain(pipe);
    CHECK(pipe.offer_satellite_frame(eq_int_frame(4, 0, 2, kT0 + 10),
                                     kT0 + 10) == OfferResult::kQueued);
    drain(pipe);
    auto parsed = parseP2pQuakeEq(kEq551);
    CHECK(pipe.offer_network_message(
              pipe.net_renderer().renderEq(parsed->report, opt),
              kT0 + 60) == OfferResult::kSuppressedArbiter);
    // Cancellation from satellite flows.
    CHECK(pipe.offer_satellite_frame(eq_hypo_frame(340, 61, 2, 3, kT0 + 600),
                                     kT0 + 600) == OfferResult::kQueued);
    drain(pipe);
  }

  // ===== Tsunami: both orders, upgrade/downgrade/back, cancel =====
  auto tsunami_net = [&](Pipeline& pipe, TsunamiTracker& tracker,
                         const char* json, int64_t now,
                         std::optional<bool> jma) {
    auto parsed = parseP2pQuakeTsunami(json);
    if (!parsed) return OfferResult::kBadFrame;
    auto out = tracker.apply(*parsed, now, jma);
    if (!out) return OfferResult::kSuppressedArbiter;
    return pipe.offer_network_message(
        pipe.net_renderer().renderTsunami(out->report, opt), now);
  };
  {
    Pipeline pipe(&dcr_dict, &jpeq_dict);
    TsunamiTracker tracker;
    CHECK(tsunami_net(pipe, tracker,
                      "{\"code\":552,\"_id\":\"ts-1\",\"areas\":["
                      "{\"name\":\"北海道太平洋沿岸東部\",\"grade\":\"Warning\"},"
                      "{\"name\":\"北海道太平洋沿岸中部\","
                      "\"grade\":\"Warning\"}]}",
                      kT0, std::nullopt) == OfferResult::kQueued);
    // Network tsunami (dc 5/6): interrupt pacing, priority 3,
    // kind stays normal (tail/radio form unchanged).
    {
      int seen = 0;
      while (auto item = pipe.pop()) {
        ++seen;
        CHECK(item->interrupt);
        CHECK(item->priority == priority::kTsunami);
        CHECK(item->kind == SendKind::kNormal);
      }
      CHECK(seen > 0);
    }
    // Satellite subset (dw3=Warning, region 100 only): suppressed.
    CHECK(pipe.offer_satellite_frame(tsunami_frame(3, {100}, 0, 1, kT0 + 60),
                                     kT0 + 60) ==
          OfferResult::kSuppressedArbiter);
    // Satellite upgrade dw4 (Major) for region 100: sends.
    CHECK(pipe.offer_satellite_frame(tsunami_frame(4, {100}, 0, 2, kT0 + 300),
                                     kT0 + 300) == OfferResult::kQueued);
    // Satellite Dc5 tsunami: same interrupt/priority/kind form.
    {
      int seen = 0;
      while (auto item = pipe.pop()) {
        ++seen;
        CHECK(item->interrupt);
        CHECK(item->priority == priority::kTsunami);
        CHECK(item->kind == SendKind::kNormal);
      }
      CHECK(seen > 0);
    }
    // Caller wiring: satellite-side changes are noted into the
    // network tracker so its previous-grade state stays truthful.
    tracker.noteExternal("北海道太平洋沿岸東部", "MajorWarning", 100);
    // Network downgrade back to Warning both regions: sends.
    CHECK(tsunami_net(pipe, tracker,
                      "{\"code\":552,\"_id\":\"ts-1\",\"areas\":["
                      "{\"name\":\"北海道太平洋沿岸東部\",\"grade\":\"Warning\"},"
                      "{\"name\":\"北海道太平洋沿岸中部\","
                      "\"grade\":\"Warning\"}]}",
                      kT0 + 900, std::nullopt) == OfferResult::kQueued);
    drain(pipe);
    // Full cancellation, network side: sends; satellite copy of
    // the cancellation suppressed.
    CHECK(tsunami_net(pipe, tracker,
                      "{\"code\":552,\"_id\":\"ts-1\",\"cancelled\":true,"
                      "\"areas\":[]}",
                      kT0 + 3600, false) == OfferResult::kQueued);
    drain(pipe);
    CHECK(pipe.offer_satellite_frame(tsunami_frame(2, {}, 2, 3, kT0 + 3660),
                                     kT0 + 3660) ==
          OfferResult::kSuppressedArbiter);
  }
  {
    Pipeline pipe(&dcr_dict, &jpeq_dict);
    TsunamiTracker tracker;
    CHECK(pipe.offer_satellite_frame(
              tsunami_frame(3, {100, 101}, 0, 1, kT0), kT0) ==
          OfferResult::kQueued);
    drain(pipe);
    // Same regions/grades from network: suppressed.
    CHECK(tsunami_net(pipe, tracker,
                      "{\"code\":552,\"_id\":\"ts-1\",\"areas\":["
                      "{\"name\":\"北海道太平洋沿岸東部\",\"grade\":\"Warning\"},"
                      "{\"name\":\"北海道太平洋沿岸中部\","
                      "\"grade\":\"Warning\"}]}",
                      kT0 + 60, std::nullopt) ==
          OfferResult::kSuppressedArbiter);
    // Network adds a third region (advisory): new facet, sends.
    CHECK(tsunami_net(pipe, tracker,
                      "{\"code\":552,\"_id\":\"ts-1\",\"areas\":["
                      "{\"name\":\"北海道太平洋沿岸東部\",\"grade\":\"Warning\"},"
                      "{\"name\":\"北海道太平洋沿岸中部\",\"grade\":\"Warning\"},"
                      "{\"name\":\"北海道太平洋沿岸西部\","
                      "\"grade\":\"Advisory\"}]}",
                      kT0 + 300, std::nullopt) == OfferResult::kQueued);
    drain(pipe);
  }

  // ===== Volcano: level both orders; Aso eruption vs level raise
  // are different reports and both send =====
  {
    Pipeline pipe(&dcr_dict, &jpeq_dict);
    VolcanoTracker tracker;
    auto raise = parseVfvo50(vfvo50("引上げ", 13, 12));
    auto out = tracker.apply(*raise, kT0);
    CHECK(out && out->report);
    CHECK(pipe.offer_network_message(
              pipe.net_renderer().renderVolcano(*out->report, opt), kT0) ==
          OfferResult::kQueued);
    drain(pipe);
    // Satellite level-3 copy (dw13): suppressed.
    CHECK(pipe.offer_satellite_frame(volcano_frame(13, 0, 1, kT0 + 60),
                                     kT0 + 60) ==
          OfferResult::kSuppressedArbiter);
    // 2026-12-08 Aso eruption (dw52): different report, sends.
    CHECK(pipe.offer_satellite_frame(volcano_frame(52, 0, 2, kT0 + 120),
                                     kT0 + 120) == OfferResult::kQueued);
    drain(pipe);
    // Eruption repeat cycle: exact duplicate, once only.
    CHECK(pipe.offer_satellite_frame(volcano_frame(52, 0, 3, kT0 + 124),
                                     kT0 + 124) ==
          OfferResult::kSuppressedExactDup);
    // Downgrade network-side sends; satellite copy suppressed.
    auto lower = parseVfvo50(vfvo50("引下げ", 12, 13));
    auto out2 = tracker.apply(*lower, kT0 + 3600);
    CHECK(out2 && out2->report);
    CHECK(pipe.offer_network_message(
              pipe.net_renderer().renderVolcano(*out2->report, opt),
              kT0 + 3600) == OfferResult::kQueued);
    drain(pipe);
    CHECK(pipe.offer_satellite_frame(volcano_frame(12, 0, 4, kT0 + 3660),
                                     kT0 + 3660) ==
          OfferResult::kSuppressedArbiter);
    // Downgrade back up (re-raise to 3) satellite-side sends.
    CHECK(pipe.offer_satellite_frame(volcano_frame(13, 0, 5, kT0 + 7200),
                                     kT0 + 7200) == OfferResult::kQueued);
    drain(pipe);
    // Lift sends; duplicate lift suppressed.
    CHECK(pipe.offer_satellite_frame(volcano_frame(11, 0, 6, kT0 + 9000),
                                     kT0 + 9000) == OfferResult::kQueued);
    drain(pipe);
    CHECK(pipe.offer_satellite_frame(volcano_frame(11, 2, 7, kT0 + 9600),
                                     kT0 + 9600) ==
          OfferResult::kSuppressedArbiter);
  }
  {
    Pipeline pipe(&dcr_dict, &jpeq_dict);
    VolcanoTracker tracker;
    CHECK(pipe.offer_satellite_frame(volcano_frame(13, 0, 1, kT0), kT0) ==
          OfferResult::kQueued);
    drain(pipe);
    auto raise = parseVfvo50(vfvo50("引上げ", 13, 12));
    auto out = tracker.apply(*raise, kT0 + 60);
    CHECK(out && out->report);
    CHECK(pipe.offer_network_message(
              pipe.net_renderer().renderVolcano(*out->report, opt),
              kT0 + 60) == OfferResult::kSuppressedArbiter);
  }

  // ===== River: both orders, upgrade/downgrade/lift, partial
  // multi-river frame filtering =====
  {
    Pipeline pipe(&dcr_dict, &jpeq_dict);
    RiverTracker tracker;
    auto warn = parseVxko(vxko(30));
    auto out = tracker.apply(*warn, kT0);
    CHECK(out && out->report);
    CHECK(pipe.offer_network_message(
              pipe.net_renderer().renderRiver(*out->report, opt), kT0) ==
          OfferResult::kQueued);
    drain(pipe);
    // Satellite lv2 (=level3) same river: suppressed.
    CHECK(pipe.offer_satellite_frame(
              river_frame({{2, 810101000100LL}}, 0, 1, kT0 + 60),
              kT0 + 60) == OfferResult::kSuppressedArbiter);
    // Satellite frame with the same river at level3 plus another
    // river at level4: only the new river renders.
    CHECK(pipe.offer_satellite_frame(
              river_frame({{2, 810101000100LL}, {3, 830304000100LL}}, 0, 2,
                          kT0 + 300),
              kT0 + 300) == OfferResult::kQueued);
    {
      std::string sent;
      while (auto item = pipe.pop()) sent += item->text + "\n";
      CHECK(sent.find("Ara River") != std::string::npos);
      CHECK(sent.find("Teshio") == std::string::npos &&
            sent.find("TESHIO") == std::string::npos);
    }
    // Upgrade network-side sends; downgrade and lift send.
    auto danger = parseVxko(vxko(40));
    auto out2 = tracker.apply(*danger, kT0 + 3600);
    CHECK(out2 && out2->report);
    CHECK(pipe.offer_network_message(
              pipe.net_renderer().renderRiver(*out2->report, opt),
              kT0 + 3600) == OfferResult::kQueued);
    drain(pipe);
    auto down = parseVxko(vxko(22));
    auto out3 = tracker.apply(*down, kT0 + 7200);
    CHECK(out3 && out3->lifted);
    CHECK(pipe.offer_network_message(
              pipe.net_renderer().renderRiverLifted(*out3->lifted, opt),
              kT0 + 7200) == OfferResult::kQueued);
    drain(pipe);
    // Satellite copy of the downgrade state (lv for level2 has no
    // satellite code; lv1 lifted is a further change and sends).
    CHECK(pipe.offer_satellite_frame(
              river_frame({{1, 810101000100LL}}, 0, 3, kT0 + 9000),
              kT0 + 9000) == OfferResult::kQueued);
    drain(pipe);
  }

  // ===== Typhoon: both orders, next analysis, transition =====
  {
    Pipeline pipe(&dcr_dict, &jpeq_dict);
    TyphoonTracker tracker;
    auto analysis = parseVptw(vptw("台風", "2026-09-01T09:00:00+09:00"));
    auto reports = tracker.apply({*analysis}, kT0);
    CHECK(reports.size() == 1);
    CHECK(pipe.offer_network_message(
              pipe.net_renderer().renderTyphoons(
                  reports, "2026/09/01 09:00", opt),
              kT0) == OfferResult::kQueued);
    drain(pipe);
    // Satellite same analysis (9/1 00:00 UTC dt1): suppressed.
    CHECK(pipe.offer_satellite_frame(typhoon_frame(1, 0, 1, kT0 + 60),
                                     kT0 + 60) ==
          OfferResult::kSuppressedArbiter);
    // Next analysis satellite-side: sends.
    CHECK(pipe.offer_satellite_frame(typhoon_frame(1, 3, 2, kT0 + 3600),
                                     kT0 + 3600) == OfferResult::kQueued);
    drain(pipe);
    // Extratropical transition network-side: sends; satellite copy
    // of that analysis afterwards: suppressed.
    auto extra = parseVptw(vptw("温帯低気圧", "2026-09-01T12:00:00+09:00"));
    auto reports2 = tracker.apply({*extra}, kT0 + 7200);
    CHECK(reports2.size() == 1);
    CHECK(pipe.offer_network_message(
              pipe.net_renderer().renderTyphoons(
                  reports2, "2026/09/01 12:00", opt),
              kT0 + 7200) == OfferResult::kQueued);
    drain(pipe);
    CHECK(pipe.offer_satellite_frame(typhoon_frame(1, 3, 3, kT0 + 7260),
                                     kT0 + 7260) != OfferResult::kQueued);
  }
  {
    Pipeline pipe(&dcr_dict, &jpeq_dict);
    TyphoonTracker tracker;
    CHECK(pipe.offer_satellite_frame(typhoon_frame(1, 0, 1, kT0), kT0) ==
          OfferResult::kQueued);
    drain(pipe);
    auto analysis = parseVptw(vptw("台風", "2026-09-01T09:00:00+09:00"));
    auto reports = tracker.apply({*analysis}, kT0 + 60);
    CHECK(reports.size() == 1);
    CHECK(pipe.offer_network_message(
              pipe.net_renderer().renderTyphoons(
                  reports, "2026/09/01 09:00", opt),
              kT0 + 60) == OfferResult::kSuppressedArbiter);
  }

  // ===== Typhoon forecast steps: same Bt/Dt, different Du =====
  {
    Pipeline pipe(&dcr_dict, &jpeq_dict);
    // Analysis, then forecast +24h and +48h from the same base:
    // three distinct reports, all send (Du in the facet).
    CHECK(pipe.offer_satellite_frame(typhoon_frame(1, 0, 1, kT0), kT0) ==
          OfferResult::kQueued);
    drain(pipe);
    CHECK(pipe.offer_satellite_frame(
              typhoon_frame(1, 0, 2, kT0 + 60, 3, 24), kT0 + 60) ==
          OfferResult::kQueued);
    drain(pipe);
    CHECK(pipe.offer_satellite_frame(
              typhoon_frame(1, 0, 3, kT0 + 120, 3, 48), kT0 + 120) ==
          OfferResult::kQueued);
    drain(pipe);
    // Same forecast step again (new seq): suppressed.
    CHECK(pipe.offer_satellite_frame(
              typhoon_frame(1, 0, 4, kT0 + 180, 3, 48), kT0 + 180) !=
          OfferResult::kQueued);
  }

  // ===== Origin-minute alias (2026-12-18 real duplicates):
  // P2P EEW origin 21:54 vs DCR EEW origin 21:55, same
  // epicenter/M/I -- both sent.  P2P EQ 21:50 vs Wolfx EQ
  // 21:49, same epicenter/M/I -- both sent. =====
  {
    Pipeline pipe(&dcr_dict, &jpeq_dict);
    EewEvent ev;
    ev.code = 556;
    ev.eventId = "eew-alias";
    ev.serial = 1;
    ev.hypocenterName = "千葉県北東部";
    ev.magnitude = 6.1;
    ev.maxScale = 50;
    ev.originTimeKey = "2026/12/08 14:09:00";
    ev.originTimeDisplay = "2026/12/08 14:09";
    CHECK(pipe.offer_network_eew(ev, opt, kT0) == OfferResult::kQueued);
    drain(pipe);
    // Satellite copy, origin minute +1 (05:10 UTC): suppressed.
    CHECK(pipe.offer_satellite_frame(eew_frame(61, 7, 0, 1, kT0 + 10, 10),
                                     kT0 + 10) ==
          OfferResult::kSuppressedArbiter);
    // Satellite revision (magnitude changed), minute +1: sends.
    CHECK(pipe.offer_satellite_frame(eew_frame(65, 7, 0, 2, kT0 + 30, 10),
                                     kT0 + 30) == OfferResult::kQueued);
    drain(pipe);
  }
  {
    // Satellite first, network serial 1 one minute earlier:
    // suppressed; serial 2 (update, same values): sends.
    Pipeline pipe(&dcr_dict, &jpeq_dict);
    CHECK(pipe.offer_satellite_frame(eew_frame(61, 7, 0, 1, kT0, 10),
                                     kT0) == OfferResult::kQueued);
    drain(pipe);
    EewEvent ev;
    ev.code = 556;
    ev.eventId = "eew-alias2";
    ev.serial = 1;
    ev.hypocenterName = "千葉県北東部";
    ev.magnitude = 6.1;
    ev.maxScale = 50;
    ev.originTimeKey = "2026/12/08 14:09:00";
    CHECK(pipe.offer_network_eew(ev, opt, kT0 + 10) ==
          OfferResult::kSuppressedArbiter);
    ev.serial = 2;
    CHECK(pipe.offer_network_eew(ev, opt, kT0 + 30) ==
          OfferResult::kQueued);
    drain(pipe);
  }
  {
    // EQ WFX/P2P: P2P final 21:50 first, Wolfx final 21:49
    // same epicenter/M/I: suppressed.  Reverse order too.
    const char* kP2pAmakusa = R"JSON({
      "code": 551, "_id": "eq-amakusa",
      "earthquake": {"time": "2026/12/18 21:50:00", "maxScale": 20,
        "domesticTsunami": "None",
        "hypocenter": {"name": "熊本県天草・芦北地方",
                       "magnitude": 2.8, "depth": 10,
                       "latitude": 32.4, "longitude": 130.5}},
      "points": [{"pref": "熊本県", "addr": "八代市", "scale": 20}]
    })JSON";
    const char* kWolfxAmakusa = R"JSON({
      "No1": {"EventID": "20261218214900",
              "time_full": "2026/12/18 21:49:00",
              "location": "熊本県天草・芦北地方",
              "magnitude": "2.8", "shindo": "2", "depth": "10km",
              "latitude": "32.4", "longitude": "130.5",
              "info": "津波の心配はありません"}
    })JSON";
    Pipeline pipe(&dcr_dict, &jpeq_dict);
    auto p2p = parseP2pQuakeEq(kP2pAmakusa);
    CHECK(p2p.has_value());
    CHECK(pipe.offer_network_message(
              pipe.net_renderer().renderEq(p2p->report, opt), kT0) ==
          OfferResult::kQueued);
    drain(pipe);
    auto wolfx = parseWolfxEqList(kWolfxAmakusa);
    CHECK(wolfx.size() == 1);
    CHECK(pipe.offer_network_message(
              pipe.net_renderer().renderEq(wolfx[0].report, opt),
              kT0 + 60) == OfferResult::kSuppressedArbiter);
    Pipeline pipe2(&dcr_dict, &jpeq_dict);
    CHECK(pipe2.offer_network_message(
              pipe2.net_renderer().renderEq(wolfx[0].report, opt),
              kT0) == OfferResult::kQueued);
    drain(pipe2);
    CHECK(pipe2.offer_network_message(
              pipe2.net_renderer().renderEq(p2p->report, opt),
              kT0 + 60) == OfferResult::kSuppressedArbiter);
    // Distinct quake 10 minutes later, same epicenter/M/I: sends.
    auto later = parseP2pQuakeEq(
        std::string(kP2pAmakusa).replace(
            std::string(kP2pAmakusa).find("21:50"), 5, "22:00"));
    CHECK(later.has_value());
    CHECK(pipe.offer_network_message(
              pipe.net_renderer().renderEq(later->report, opt),
              kT0 + 600) == OfferResult::kQueued);
    drain(pipe);
  }

  // ===== Internal category separation (2026-12-19): EEW, EQ and
  // tsunami of the same event are separate packets/subjects.
  // None suppresses another; a duplicate tsunami does not stop
  // a changed EQ, and priority ranks stay tsunami < EQ.
  {
    Pipeline pipe(&dcr_dict, &jpeq_dict);
    CHECK(pipe.offer_satellite_frame(eew_frame(61, 7, 0, 1, kT0), kT0) ==
          OfferResult::kQueued);
    drain(pipe);
    CHECK(pipe.offer_satellite_frame(eq_hypo_frame(340, 61, 0, 2, kT0 + 60),
                                     kT0 + 60) == OfferResult::kQueued);
    drain(pipe);
    CHECK(pipe.offer_satellite_frame(
              tsunami_frame(3, {100}, 0, 3, kT0 + 120), kT0 + 120) ==
          OfferResult::kQueued);
    drain(pipe);
    // Same tsunami again (new frame, same state): suppressed.
    CHECK(pipe.offer_satellite_frame(
              tsunami_frame(3, {100}, 0, 4, kT0 + 180), kT0 + 180) !=
          OfferResult::kQueued);
    // Changed EQ magnitude after that: still sends.
    CHECK(pipe.offer_satellite_frame(eq_hypo_frame(340, 65, 1, 5, kT0 + 240),
                                     kT0 + 240) == OfferResult::kQueued);
    drain(pipe);
    CHECK(normalPriorityForText("[[NW PACIFIC TSUNAMI]] x") ==
          priority::kTsunami);
    CHECK(normalPriorityForText("[NW PACIFIC TSUNAMI] x") ==
          priority::kTsunami);
    CHECK(normalPriorityForText("[U/G: TSUNAMI WARNING] x") ==
          priority::kTsunami);
    CHECK(normalPriorityForText("[EEW] x") == priority::kEew);
    CHECK(normalPriorityForText("<<L-ALERT>> x") == priority::kJalert);
    CHECK(priority::kTsunami < priority::kNormalEq);
  }

  // ===== Satellite repeat cycles: once =====
  {
    Pipeline pipe(&dcr_dict, &jpeq_dict);
    int queued = 0;
    for (int i = 0; i < 5; ++i) {
      if (pipe.offer_satellite_frame(
              volcano_frame(52, 0, 10 + i, kT0 + i * 4), kT0 + i * 4) ==
          OfferResult::kQueued)
        ++queued;
    }
    CHECK(queued == 1);
    CHECK(pipe.counters().exact_duplicates == 4);
    drain(pipe);
  }

  std::printf("cross_dedup: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail == 0 ? 0 : 1;
}

// Host tests for network telegram parsers + cross-path identity
// (net_parse.h / cross_key.h).  Synthetic payloads in the real
// formats (P2PQuake 551/552, Wolfx jma_eq, JMA XML VXSE53/VTSE41/
// VFVO50/VPTW60/VXKO, Atom feed).  Argument: jpeq_dict.bin path.
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

#include "jpeq_lite/dictionary.hpp"
#include "jpeq_lite/net_parse.h"
#include "jpeq_lite/weather_state.h"

using namespace jpeq_lite;

static int g_checks = 0, g_failures = 0;
static void expectEq(const std::string& got, const std::string& want,
                     const char* what) {
  ++g_checks;
  if (got != want) {
    ++g_failures;
    std::printf("FAIL %s\n  got:  %s\n  want: %s\n", what, got.c_str(),
                want.c_str());
  }
}
static void expectTrue(bool cond, const char* what) {
  ++g_checks;
  if (!cond) {
    ++g_failures;
    std::printf("FAIL %s\n", what);
  }
}
static std::string facetSummary(const CrossIdentity& id) {
  std::string out;
  for (const auto& f : id.facets) {
    if (!out.empty()) out += ";";
    out += f.subject + "/" + f.name + "=" + f.value;
  }
  return out;
}

static const char* kEq551 = R"JSON({
  "code": 551, "_id": "eq-1",
  "earthquake": {
    "time": "2026/12/08 14:09:00", "maxScale": 50,
    "domesticTsunami": "None",
    "hypocenter": {"name": "千葉県北東部", "magnitude": 6.1,
                   "depth": 40, "latitude": 35.6, "longitude": 140.1}
  },
  "points": [{"pref": "千葉県", "addr": "千葉市", "scale": 50},
             {"pref": "東京都", "addr": "千代田区", "scale": 40}]
})JSON";

static const char* kVxse53 = R"XML(<?xml version="1.0" encoding="UTF-8"?>
<Report xmlns="http://xml.kishou.go.jp/jmaxml1/">
 <Control><Title>震源・震度に関する情報</Title><Status>通常</Status></Control>
 <Head><Title>震源・震度に関する情報</Title>
  <ReportDateTime>2026-12-08T14:12:00+09:00</ReportDateTime>
  <EventID>20261208140900</EventID><InfoType>発表</InfoType></Head>
 <Body>
  <Earthquake>
   <OriginTime>2026-12-08T14:09:00+09:00</OriginTime>
   <Hypocenter><Area><Name>千葉県北東部</Name><Code>340</Code>
    <Coordinate>+35.6+140.1-40000/</Coordinate></Area></Hypocenter>
   <Magnitude type="Mj">6.1</Magnitude>
  </Earthquake>
  <Intensity><Observation><MaxInt>5+</MaxInt>
   <Pref><Name>千葉県</Name><MaxInt>5+</MaxInt></Pref>
   <Pref><Name>東京都</Name><MaxInt>4</MaxInt></Pref>
  </Observation></Intensity>
  <Comments><ForecastComment><Text>この地震による津波の心配はありません。</Text>
  </ForecastComment></Comments>
 </Body>
</Report>)XML";

static std::string vfvo50(const char* condition, int kind, int last_kind,
                          const char* report_time) {
  std::string xml =
      "<Report><Control><Status>通常</Status></Control>"
      "<Head><Title>噴火警報（火口周辺）</Title><ReportDateTime>";
  xml += report_time;
  xml += "</ReportDateTime><EventID>vol-1</EventID>"
         "<InfoType>発表</InfoType></Head><Body>"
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

static std::string vxko(int kind, const char* report_time) {
  std::string xml =
      "<Report><Control><Status>通常</Status></Control>"
      "<Head><Title>天塩川洪水警報</Title><ReportDateTime>";
  xml += report_time;
  xml += "</ReportDateTime><EventID>river-1</EventID>"
         "<InfoType>発表</InfoType></Head><Body>"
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
         "<Direction>北西</Direction>"
         "<Speed unit=\"km/h\">15</Speed>"
         "<Pressure unit=\"hPa\">960</Pressure>"
         "</CenterPart></Property></Kind></Item>"
         "<Item><Kind><Property><Type>風</Type><WindPart>"
         "<WindSpeed condition=\"最大風速\" unit=\"m/s\">40</WindSpeed>"
         "<WindSpeed condition=\"最大瞬間風速\" unit=\"m/s\">60</WindSpeed>"
         "</WindPart></Property></Kind></Item>"
         "</MeteorologicalInfo></MeteorologicalInfos></Body></Report>";
  return xml;
}

int main(int argc, char** argv) {
  if (argc < 2) {
    std::printf("usage: %s <jpeq_dict.bin>\n", argv[0]);
    return 2;
  }
  std::ifstream in(argv[1], std::ios::binary);
  std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)),
                             std::istreambuf_iterator<char>());
  Dictionary dict;
  std::string err;
  expectTrue(dict.load(bytes.data(), bytes.size(), true, &err),
             "dict load");
  NetRenderer renderer(&dict);
  RenderOptions opt;
  const int64_t kT0 = *parseIso8601ToEpoch("2026-12-08T05:10:00Z");

  // ---- P2PQuake 551: fields + canonical identity
  {
    auto parsed = parseP2pQuakeEq(kEq551);
    expectTrue(parsed.has_value(), "551 parses");
    expectEq(parsed->report.hypocenter_name_jp, "千葉県北東部", "551 name");
    expectTrue(parsed->report.max_scale == 50, "551 maxScale");
    expectTrue(parsed->report.points.size() == 2, "551 points");
    // Origin 2026/12/08 14:09 JST = 05:09 UTC; 千葉県北東部 ep340.
    expectEq(facetSummary(parsed->report.cross),
             "eq|12/08 05:09|ep340/hypo=ma61;"
             "eqint|12/08 05:09/int=i5+",
             "551 cross identity");
    auto msg = renderer.renderEq(parsed->report, opt);
    expectTrue(!msg.lines.empty() && !msg.cross.empty(),
               "551 renders with identity");
    expectTrue(!parseP2pQuakeEq("{\"code\":552}").has_value(),
               "551 rejects other code");
    expectTrue(!parseP2pQuakeEq("{broken").has_value(),
               "551 rejects malformed JSON");
    expectTrue(!parseP2pQuakeEq(std::string(300000, ' ')).has_value(),
               "551 rejects oversize input");
  }

  // ---- Wolfx jma_eqlist: same identity as 551 for the same
  // quake (the single jma_eq form this test used was replaced
  // by the eqlist route; found stale 2026-12-22).
  {
    auto list = parseWolfxEqList(
        "{\"No1\":{\"EventID\":\"eq-1\","
        "\"time_full\":\"2026/12/08 14:09:00\","
        "\"location\":\"千葉県北東部\",\"magnitude\":\"6.1\","
        "\"shindo\":\"5+\",\"depth\":\"40\","
        "\"latitude\":\"35.6\",\"longitude\":\"140.1\","
        "\"info\":\"\"}}");
    expectTrue(list.size() == 1, "jma_eqlist parses");
    expectEq(facetSummary(list[0].report.cross),
             "eq|12/08 05:09|ep340/hypo=ma61;"
             "eqint|12/08 05:09/int=i5+",
             "jma_eq identity equals 551 identity");
  }

  // ---- VXSE53 XML: same identity again (code + name agree)
  {
    auto parsed = parseVxseEq(kVxse53);
    expectTrue(parsed.has_value(), "VXSE53 parses");
    expectEq(parsed->report.time_display, "2026/12/08 14:09:00",
             "VXSE origin display JST");
    expectTrue(parsed->report.max_scale == 50, "VXSE MaxInt 5+");
    expectTrue(parsed->report.points.size() == 2, "VXSE pref points");
    expectEq(parsed->report.domestic_tsunami, "None",
             "VXSE no-tsunami comment");
    expectEq(facetSummary(parsed->report.cross),
             "eq|12/08 05:09|ep340/hypo=ma61;"
             "eqint|12/08 05:09/int=i5+",
             "VXSE identity equals 551 identity");
    // Chunked SAX feed equivalence (byte-at-a-time through XmlSax
    // via a re-parse of the same telegram in pieces is covered by
    // the scanner test below).
    expectTrue(!parseVxseEq("<Report><Head></Report>").has_value(),
               "VXSE rejects mismatched tags");
  }

  // ---- XmlSax chunking + entities + bounds
  {
    std::string collected;
    XmlSax::Handler handler;
    handler.on_text = [&](std::string_view t) { collected += t; };
    XmlSax sax(handler);
    std::string xml = "<a x=\"1&amp;2\">te&amp;xt<b/>tail</a>";
    bool ok = true;
    for (char c : xml) ok = sax.feed(std::string_view(&c, 1)) && ok;
    expectTrue(ok && sax.finish(), "SAX byte-at-a-time feed");
    expectEq(collected, "te&xttail", "SAX entity decode");
    XmlSax deep(XmlSax::Handler{});
    std::string nested;
    for (int i = 0; i < 40; ++i) nested += "<a>";
    expectTrue(!deep.feed(nested), "SAX depth cap");
    XmlSax big(XmlSax::Handler{});
    expectTrue(!big.feed(std::string(XmlSax::kMaxInputBytes + 1, 'x')),
               "SAX input cap");
  }

  // ---- Atom entries + processed ids
  {
    auto entries = scanAtomEntries(
        "<feed><entry><id>urn:1</id>"
        "<link href=\"https://example.invalid/a.xml\"/>"
        "<updated>2026-12-08T05:10:00Z</updated></entry>"
        "<entry><id>urn:2</id><link href=\"https://example.invalid/b.xml\"/>"
        "<updated>2026-12-08T05:11:00Z</updated></entry></feed>",
        16);
    expectTrue(entries && entries->size() == 2, "atom entries");
    expectEq((*entries)[0].href, "https://example.invalid/a.xml",
             "atom href");
    auto filtered = scanAtomEntriesFiltered(
        "<feed><entry><id>urn:1</id>"
        "<link href=\"https://example.invalid/VPWW55_a.xml\"/>"
        "<updated>2026-12-08T05:10:00Z</updated></entry>"
        "<entry><id>urn:2</id><link href=\"https://example.invalid/VXKO_b.xml\"/>"
        "<updated>2026-12-08T05:11:00Z</updated></entry></feed>",
        16, {"VPWW55"});
    expectTrue(filtered && filtered->size() == 1 &&
                   (*filtered)[0].id == "urn:1",
               "atom filtered scan keeps matching href only");
    // extra_l.xml regression: the long feed is ~2.5 MiB, above
    // the 1 MiB telegram cap; the Atom scan must accept it.
    {
      std::string big_feed = "<feed>";
      for (int i = 0; i < 9000; ++i)
        big_feed += "<entry><id>urn:" + std::to_string(i) +
                    "</id><link href=\"https://example.invalid/"
                    "VPWW55_420000.xml\"/><updated>"
                    "2026-12-08T05:10:00Z</updated></entry>";
      big_feed += "</feed>";
      expectTrue(big_feed.size() > XmlSax::kMaxInputBytes,
                 "big feed exceeds telegram cap");
      auto big_entries =
          scanAtomEntriesFiltered(big_feed, 2048, {"VPWW55"});
      expectTrue(big_entries && big_entries->size() == 2048,
                 "atom scan accepts extra_l-sized feed");
    }
    ProcessedIds ids(2);
    expectTrue(ids.record("a") && !ids.record("a"), "processed ids dedup");
    expectTrue(ids.record("b") && ids.record("c") && !ids.contains("a"),
               "processed ids ring evicts oldest");
  }

  // ---- P2PQuake 552 + tracker transitions
  {
    auto first = parseP2pQuakeTsunami(
        "{\"code\":552,\"_id\":\"ts-1\",\"cancelled\":false,"
        "\"areas\":[{\"name\":\"北海道太平洋沿岸東部\",\"grade\":\"Warning\"},"
        "{\"name\":\"北海道太平洋沿岸中部\",\"grade\":\"Advisory\"}]}");
    expectTrue(first.has_value(), "552 parses");
    TsunamiTracker tracker;
    auto out1 = tracker.apply(*first, kT0, std::nullopt);
    expectTrue(out1.has_value(), "552 first issue sends");
    expectEq(facetSummary(out1->report.cross),
             "tsunami/r100=g2;tsunami/r101=g1",
             "552 facets: region name joins to satellite codes");
    expectTrue(!tracker.apply(*first, kT0 + 60, std::nullopt).has_value(),
               "552 repeat suppressed by tracker");
    auto upgrade = parseP2pQuakeTsunami(
        "{\"code\":552,\"_id\":\"ts-1\",\"cancelled\":false,"
        "\"areas\":[{\"name\":\"北海道太平洋沿岸東部\","
        "\"grade\":\"MajorWarning\"},"
        "{\"name\":\"北海道太平洋沿岸中部\",\"grade\":\"Advisory\"}]}");
    auto out2 = tracker.apply(*upgrade, kT0 + 300, std::nullopt);
    expectTrue(out2.has_value() &&
                   out2->report.prev_grades.size() == 2,
               "552 upgrade sends with prev grades");
    auto downgrade = parseP2pQuakeTsunami(
        "{\"code\":552,\"_id\":\"ts-1\",\"cancelled\":false,"
        "\"areas\":[{\"name\":\"北海道太平洋沿岸東部\",\"grade\":\"Warning\"}]}");
    auto out3 = tracker.apply(*downgrade, kT0 + 900, std::nullopt);
    expectTrue(out3.has_value(), "552 downgrade+partial lift sends");
    expectTrue(facetSummary(out3->report.cross).find("=g0") !=
                   std::string::npos,
               "552 lifted area facet g0");
    auto cancel = parseP2pQuakeTsunami(
        "{\"code\":552,\"_id\":\"ts-1\",\"cancelled\":true,\"areas\":[]}");
    expectTrue(!tracker.apply(*cancel, kT0 + 960, true).has_value(),
               "552 cancel blocked while JMA active");
    auto out4 = tracker.apply(*cancel, kT0 + 1500, false);
    expectTrue(out4.has_value() && out4->report.cancelled &&
                   out4->report.cross.clear_subjects,
               "552 cancel sends and clears subject");
  }

  // ---- VTSE41 XML
  {
    auto parsed = parseVtsegTsunami(
        "<Report><Head><ReportDateTime>2026-12-08T14:20:00+09:00"
        "</ReportDateTime><EventID>ts-2</EventID>"
        "<InfoType>発表</InfoType></Head><Body><Tsunami><Forecast>"
        "<Item><Kind><Name>津波警報</Name><Code>51</Code></Kind>"
        "<Areas><Area><Name>北海道太平洋沿岸東部</Name>"
        "<Code>100</Code></Area></Areas>"
        "<FirstHeight><ArrivalTime>2026-12-08T14:50:00+09:00"
        "</ArrivalTime></FirstHeight>"
        "<MaxHeight><TsunamiHeight>3m</TsunamiHeight></MaxHeight>"
        "</Item></Forecast></Tsunami></Body></Report>");
    expectTrue(parsed.has_value(), "VTSE41 parses");
    expectTrue(parsed->areas.size() == 1 &&
                   parsed->areas[0].grade == "Warning" &&
                   parsed->area_codes[0] == 100 &&
                   parsed->areas[0].arrival == "14:50",
               "VTSE41 grade/code/arrival from Kind Name + Area Code");
  }

  // ---- VFVO50 Aso + tracker level transitions
  {
    auto raise = parseVfvo50(
        vfvo50("引上げ", 13, 12, "2026-12-08T14:15:00+09:00"));
    expectTrue(raise.has_value(), "VFVO50 parses");
    expectTrue(raise->level == 3 && raise->last_level == 2 &&
                   raise->volcano_code == 503,
               "VFVO50 level/last/code (Aso 503)");
    VolcanoTracker tracker;
    auto out1 = tracker.apply(*raise, kT0);
    expectTrue(out1 && out1->report && out1->report->level == 3 &&
                   out1->report->old_level == 2,
               "VFVO50 raise sends");
    expectEq(facetSummary(out1->report->cross),
             "volcano|vo503/level=3", "VFVO50 identity");
    expectTrue(!tracker.apply(*raise, kT0 + 600).has_value(),
               "VFVO50 repeat suppressed");
    auto lower = parseVfvo50(
        vfvo50("引下げ", 12, 13, "2026-12-08T20:00:00+09:00"));
    auto out2 = tracker.apply(*lower, kT0 + 3600);
    expectTrue(out2 && out2->report && out2->lifted,
               "VFVO50 downgrade sends report + notice");
    auto back = parseVfvo50(
        vfvo50("引上げ", 13, 12, "2026-12-08T22:00:00+09:00"));
    expectTrue(tracker.apply(*back, kT0 + 7200).has_value(),
               "VFVO50 downgrade-back (re-raise) sends");
    auto lift = parseVfvo50(
        vfvo50("解除", 11, 13, "2026-12-09T09:00:00+09:00"));
    auto out4 = tracker.apply(*lift, kT0 + 90000);
    expectTrue(out4 && out4->lifted &&
                   out4->lifted->items[0].old_level == 3,
               "VFVO50 lift sends");
  }

  // ---- volcano warning JSON seeding list (Aso long-standing L2)
  {
    auto seeded = parseVolcanoWarningJson(
        "[{\"reportDatetime\":\"2026-09-01T16:00:00+09:00\","
        "\"eventId\":\"503\",\"volcanoInfos\":["
        "{\"type\":\"噴火警報・予報（対象火山）\",\"items\":[{"
        "\"name\":\"レベル２（火口周辺規制）\",\"code\":\"12\","
        "\"lastCode\":\"13\",\"condition\":\"引下げ\","
        "\"areas\":[{\"name\":\"阿蘇山\",\"code\":\"503\"}]}]},"
        "{\"type\":\"噴火警報・予報（対象市町村等）\",\"items\":[{"
        "\"name\":\"火口周辺警報\",\"code\":\"02\","
        "\"areas\":[{\"name\":\"熊本県阿蘇市\",\"code\":\"4321400\"}]}]}]},"
        "{\"reportDatetime\":\"2007-12-01T10:01:00+09:00\","
        "\"eventId\":\"329\",\"volcanoInfos\":[{"
        "\"type\":\"噴火警報・予報（対象火山）\",\"items\":[{"
        "\"name\":\"火口周辺危険\",\"code\":\"22\","
        "\"condition\":\"継続\","
        "\"areas\":[{\"name\":\"硫黄島\",\"code\":\"329\"}]}]}]}]");
    expectTrue(seeded.size() == 1, "warning JSON keeps level>=2 only");
    expectTrue(seeded[0].volcano_name_jp == "阿蘇山" &&
                   seeded[0].level == 2 && seeded[0].last_level == 3 &&
                   seeded[0].volcano_code == 503 &&
                   seeded[0].report_time == "16:00",
               "warning JSON Aso fields");
    VolcanoTracker tracker;
    tracker.seed(seeded[0], kT0);
    expectTrue(tracker.snapshots().size() == 1 &&
                   tracker.snapshots()[0].level == 2,
               "seeded Aso visible to DM #VOL");
    expectTrue(parseVolcanoWarningJson("not json").empty(),
               "warning JSON garbage -> empty");
  }

  // ---- VXKO river + tracker
  {
    auto warn = parseVxko(vxko(30, "2026-09-01T10:00:00+09:00"));
    expectTrue(warn.has_value() && warn->level == 3 &&
                   warn->river_code == "810101000100",
               "VXKO parses level + forecast-area code");
    RiverTracker tracker;
    auto out1 = tracker.apply(*warn, kT0);
    expectTrue(out1 && out1->report, "VXKO level3 sends");
    expectEq(facetSummary(out1->report->cross),
             "river|810101000100/level=3",
             "VXKO identity subject is the satellite pl code");
    expectTrue(!tracker.apply(*warn, kT0 + 600).has_value(),
               "VXKO repeat suppressed");
    auto danger = parseVxko(vxko(40, "2026-09-01T12:00:00+09:00"));
    expectTrue(tracker.apply(*danger, kT0 + 3600).has_value(),
               "VXKO upgrade sends");
    auto down = parseVxko(vxko(22, "2026-09-01T18:00:00+09:00"));
    auto out3 = tracker.apply(*down, kT0 + 7200);
    expectTrue(out3 && out3->lifted && out3->lifted->new_level == 2,
               "VXKO downgrade code sends notice");
    auto again = parseVxko(vxko(30, "2026-09-01T20:00:00+09:00"));
    expectTrue(tracker.apply(*again, kT0 + 10800).has_value(),
               "VXKO re-raise after downgrade sends");
    auto lifted = parseVxko(vxko(10, "2026-09-02T06:00:00+09:00"));
    auto out5 = tracker.apply(*lifted, kT0 + 50000);
    expectTrue(out5 && out5->lifted && out5->lifted->new_level == 1,
               "VXKO lift sends");
  }

  // ---- VPTW typhoon + tracker transitions
  {
    auto analysis = parseVptw(vptw("台風", "2026-09-01T09:00:00+09:00"));
    expectTrue(analysis.has_value() && analysis->report.number == "7" &&
                   analysis->report.pressure_hpa == "960" &&
                   analysis->report.max_wind_ms == "40",
               "VPTW parses analysis");
    TyphoonTracker tracker;
    auto out1 = tracker.apply({*analysis}, kT0);
    expectTrue(out1.size() == 1 &&
                   out1[0].transition ==
                       TyphoonReport::Transition::kNewBirth,
               "VPTW birth sends");
    expectEq(facetSummary(out1[0].cross),
             "typhoon|no7/analysis=09/01 00:00|dt1",
             "VPTW identity analysis minute UTC");
    expectTrue(tracker.apply({*analysis}, kT0 + 3600).empty(),
               "VPTW unchanged poll suppressed");
    auto extra = parseVptw(vptw("温帯低気圧", "2026-09-03T09:00:00+09:00"));
    auto out2 = tracker.apply({*extra}, kT0 + 172800);
    expectTrue(out2.size() == 1 &&
                   out2[0].transition ==
                       TyphoonReport::Transition::kExtratropical &&
                   out2[0].cross.force_emit,
               "VPTW extratropical transition sends");
    expectTrue(tracker.checkDissipated(kT0 + 172800 + 7 * 3600).empty(),
               "VPTW no dissipation after extratropical");
  }

  // ---- name-table joins and fallbacks
  expectTrue(epicenterCodeForName("千葉県北東部") == 340, "ep join 340");
  expectTrue(volcanoCodeForName("阿蘇山") == 503, "vo join 503");
  expectTrue(tsunamiRegionCodeForName("北海道太平洋沿岸東部") == 100,
             "tsunami region join 100");
  expectTrue(!epicenterCodeForName("存在しない震源名").has_value(),
             "unknown epicenter name: no guessed code");


  // ---- R8 JSON + VPWW XML + megaquake
  {
    const char* r8 =
        "[{\"reportDatetime\":\"2026-12-13T18:00:00+09:00\","
        "\"warning\":{\"class10Items\":["
        "{\"areaCode\":\"130010\",\"kinds\":["
        "{\"code\":\"03\",\"status\":\"継続\"},"
        "{\"code\":\"10\",\"status\":\"解除\"}]},"
        "{\"areaCode\":\"140010\",\"kinds\":["
        "{\"code\":\"02\",\"status\":\"発表\"}]}]}},"
        "{\"reportDatetime\":\"2026-12-13T19:00:00+09:00\","
        "\"warning\":{\"class10Items\":["
        "{\"areaCode\":\"130010\",\"kinds\":["
        "{\"code\":\"33\",\"status\":\"発表\"}]}]}}]";
    auto parsed = parseR8Json(r8, 130000);
    expectTrue(parsed.has_value() && parsed->areas.size() == 1 &&
                   parsed->areas[0].areaCode == 130010 &&
                   parsed->areas[0].kindCodes.size() == 2 &&
                   parsed->areas[0].kindCodes[0] == 3 &&
                   parsed->areas[0].kindCodes[1] == 33,
               "R8: office filter + kinds union across elements");
    // Regression 2026-12-18 Shonai: R8 elements are per
    // phenomenon family.  The newer wave element (06:50,
    // code 07) must not erase the storm kind (04:53, code
    // 05) from its own element, array order must not matter,
    // a codeless none entry clears nothing, and a newer
    // coded 解除 lifts only its own kind (code 12 here).
    const char* r8_shonai =
        "[{\"reportDatetime\":\"2026-12-18T06:50:00+09:00\","
        "\"warning\":{\"class10Items\":[{\"areaCode\":\"060030\","
        "\"kinds\":[{\"code\":\"07\",\"status\":\"発表\"}]}]}},"
        "{\"reportDatetime\":\"2026-12-18T04:53:00+09:00\","
        "\"warning\":{\"class10Items\":[{\"areaCode\":\"060030\","
        "\"kinds\":[{\"code\":\"05\",\"status\":\"継続\"},"
        "{\"code\":\"12\",\"status\":\"継続\"}]}]}},"
        "{\"reportDatetime\":\"2026-12-18T07:04:00+09:00\","
        "\"warning\":{\"class10Items\":[{\"areaCode\":\"060030\","
        "\"kinds\":[{\"code\":\"12\",\"status\":\"解除\"}]},"
        "{\"areaCode\":\"060010\",\"kinds\":"
        "[{\"status\":\"発表警報・注意報はなし\"}]}]}}]";
    auto shonai = parseR8Json(r8_shonai, 60000);
    expectTrue(shonai.has_value() && shonai->areas.size() == 1 &&
                   shonai->areas[0].areaCode == 60030 &&
                   shonai->areas[0].kindCodes.size() == 2 &&
                   shonai->areas[0].kindCodes[0] == 5 &&
                   shonai->areas[0].kindCodes[1] == 7,
               "R8: Shonai storm survives newer wave element");
    // Same state through WeatherStateTable: no false lifted.
    if (shonai) {
      WeatherStateTable w;
      w.seedWithoutSend(shonai->areas, 2000000000);
      w.apply(shonai->areas, 2000000060);
      expectTrue(w.pendingLiftedCount() == 0 &&
                     w.kindsOf(60030).size() == 2,
                 "R8: Shonai re-poll produces no lifted");
    }
    expectTrue(parsed && parsed->latest_epoch > 0, "R8: latest epoch");
    expectTrue(!parseR8Json("[{\"reportDatetime\":", 130000).has_value(),
               "R8: malformed rejected");

    auto vpww = [](const char*, const char* dt, const char* kind,
                   const char* status) {
      return std::string(
                 "<?xml version=\"1.0\"?><Report>"
                 "<Control><Status>通常</Status></Control>"
                 "<Head><ReportDateTime>") +
             dt +
             "</ReportDateTime></Head><Body>"
             "<Warning type=\"気象警報・注意報（一次細分区域等）\">"
             "<Item><Kind><Code>" +
             kind + "</Code><Status>" + status +
             "</Status></Kind>"
             "<Area><Name>東京地方</Name><Code>130010</Code></Area>"
             "</Item>"
             "<Item><Kind><Code>10</Code>"
             "<Status>発表警報・注意報はなし</Status></Kind>"
             "<Area><Name>伊豆諸島北部</Name><Code>130020</Code></Area>"
             "</Item>"
             "<Item><Kind><Code>03</Code><Status>発表</Status></Kind>"
             "<Area><Name>未知</Name><Code>999999</Code></Area></Item>"
             "</Warning></Body></Report>";
    };
    auto snap53 = parseVpww(
        vpww("VPWW53", "2026-12-13T18:00:00+09:00", "03", "発表"),
        "130000", "VPWW53");
    expectTrue(snap53.has_value() && snap53->covered.size() == 2 &&
                   snap53->areas.size() == 1 &&
                   snap53->unknown_areas.size() == 1,
               "VPWW: covered/areas/unknown split");
    XmlWarningState xml_state;
    expectTrue(xml_state.addSnapshot(*snap53), "VPWW53 snapshot kept");
    auto snap55 = parseVpww(
        vpww("VPWW55", "2026-12-13T17:00:00+09:00", "33", "発表"),
        "130000", "VPWW55");
    expectTrue(xml_state.addSnapshot(*snap55), "VPWW55 snapshot kept");
    auto assembled = xml_state.assemble();
    bool primary_wins = false;
    for (const auto& a : assembled.areas)
      if (a.areaCode == 130010 && a.kindCodes.size() == 1 &&
          a.kindCodes[0] == 33)
        primary_wins = true;
    expectTrue(primary_wins,
               "XML state: primary VPWW55 wins over newer VPWW53");

    const char* vxse62 =
        "<Report><Control><Status>通常</Status></Control>"
        "<Head><InfoType>発表</InfoType>"
        "<ReportDateTime>2026-12-13T19:00:00+09:00</ReportDateTime>"
        "<Headline><Text>南海トラフ地震臨時情報（巨大地震警戒）"
        "を発表しました。調査中です。</Text></Headline></Head>"
        "<Body/></Report>";
    auto mega = parseMegaquake(vxse62, false);
    expectTrue(mega.has_value() && !mega->unknown_headline,
               "VXSE62 headline parsed");
    auto lines = megaquakeLines(*mega, "2026/12/13 19:05");
    expectTrue(lines.size() == 2 &&
                   lines[0] == "[[MEGAQUAKE WR]] 2026/12/13 19:00" &&
                   lines[1].find("<ALERT>") != std::string::npos,
               "VXSE62 alert before surveying (Python order)");
    std::size_t area_count = 0;
    const auto* areas = weatherAreas(area_count);
    expectTrue(area_count == 142 && areas[0].code == 11000,
               "weather areas enumeration 142");
  }

  std::printf("net_parse: %d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}

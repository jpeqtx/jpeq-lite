// Host tests for network-side English rendering (net_render).
// Every expected string is derived from jpeq_tx_yakitama_40.py
// (v4.0); the Python line/behaviour is cited per case.
// Argument: path to core/data/jpeq_dict.bin
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

#include "jpeq_lite/dictionary.hpp"
#include "jpeq_lite/net_render.h"
#include "jpeq_lite/render.hpp"  // split_for_transport / guard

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
static std::string lines(const NetMessage& m) {
  std::string out;
  for (size_t i = 0; i < m.lines.size(); ++i) {
    if (i) out += "\n";
    out += m.lines[i].text;
  }
  return out;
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
  if (!dict.load(bytes.data(), bytes.size(), true, &err)) {
    std::printf("dict load failed: %s\n", err.c_str());
    return 2;
  }
  expectTrue(dict.entry_count() == 5485, "jpeq dict 5485 entries");
  NetRenderer r(&dict);
  RenderOptions opt;
  opt.now_epoch = 1797108720;  // 2026/12/13 05:52 JST title date

  // ---- name resolution (epicenter_en line 955: local before epicenter)
  expectEq(r.epicenterEn("千葉県北東部"), "Northeastern, CHIBA",
           "epicenter local-first order");
  expectEq(r.epicenterEn("宮城県沖"), "Off MIYAGI", "epicenter dict");
  expectEq(r.epicenterEn("存在しない震源名"), "存在しない震源名",
           "unknown name flows in Japanese");
  expectEq(r.epicenterEn("震源 調査中"), "Undetermined",
           "Wolfx preliminary hypocenter undetermined");
  expectEq(r.epicenterEn("震源調査中"), "Undetermined",
           "undetermined variant no space");
  expectEq(r.epicenterEn("不明"), "Undetermined", "unknown hypocenter");
  expectEq(r.prefEn("東京都"), "TOKYO", "pref_en line 921");
  expectEq(r.seaAreaEn("東京湾"), "Tokyo Bay", "_area_en line 1500");

  // ---- EEW first report (handle_eew lines 1930-1978): header with
  // origin time, '|' after header, M/I/D/coords parts.
  EewEvent ev;
  ev.code = 562;
  ev.eventId = "evt-1";
  ev.serial = 1;
  ev.hypocenterName = "千葉県北東部";
  ev.magnitude = 6.1;
  ev.depthKm = 40;
  ev.latitude = 35.6;
  ev.longitude = 140.1;
  ev.originTimeDisplay = "2026/12/13 05:52";
  ev.maxScale = 50;
  opt.include_map_url = true;
  auto m1 = r.renderEew(ev, opt);
  expectEq(lines(m1),
           "[EEW #1] 2026/12/13 05:52 | Northeastern, CHIBA | M:6.1 | I:5+ | "
           "D:40km | (35.6N, 140.1E)\n"
           "[EEW #1] Epicenter Map URL https://jpeqtx.github.io/map/"
           "map.html?lat=35.6&lng=140.1&type=ep",
           "EEW first + map (lines 1973, 2037)");
  expectTrue(m1.lines[0].priority == 2, "EEW priority 2");
  expectTrue(m1.content_key.empty(), "EEW key empty without hints");
  // Canonical cross-path identity needs no hints: origin minute +
  // epicenter code (千葉県北東部 = ep340) subject, magnitude and
  // intensity facets (cross_key.h).
  expectTrue(!m1.cross.empty(), "EEW cross identity without hints");
  expectEq(m1.cross.facets[0].subject, "eew|12/12 20:52|ep340",
           "EEW cross subject origin UTC + ep code");
  expectEq(m1.cross.facets[0].value, "ma61", "EEW cross hypo facet");
  expectEq(m1.cross.facets[1].value, "i5+", "EEW cross intensity facet");

  // EEW follow-up (line 1976): space after tag, no origin time.
  ev.serial = 2;
  ev.magnitude = 6.0;
  opt.include_map_url = false;
  expectEq(lines(r.renderEew(ev, opt)),
           "[EEW #2] Northeastern, CHIBA | M:6 | I:5+ | D:40km | (35.6N, 140.1E)",
           "EEW follow-up integer magnitude M:6");
  // Detail summary quoted by cancellation (line 1997, ' | ' join).
  std::string summary = r.eewDetailSummary(ev);
  expectEq(summary,
           "Northeastern, CHIBA | M:6 | I:5+ | D:40km | (35.6N, 140.1E)",
           "EEW detail summary");
  ev.isCancel = true;
  auto cancel = r.renderEew(ev, opt, summary);
  expectEq(lines(cancel),
           "[EEW] <CANCELLED> Northeastern, CHIBA | M:6 | I:5+ | "
           "D:40km | (35.6N, 140.1E)",
           "EEW cancellation quotes previous (line 1891)");
  expectTrue(cancel.is_update, "cancellation is update");
  expectEq(lines(r.renderEew(ev, opt)), "[EEW] <CANCELLED>",
           "EEW cancellation without previous (line 1892)");

  // EEW unknown magnitude/depth, very shallow, over-range (1947-1968).
  EewEvent unk;
  unk.serial = 1;
  unk.hypocenterName = "存在しない震源名";
  unk.maxScale = 30;
  unk.depthVeryShallow = true;
  expectEq(lines(r.renderEew(unk, opt)),
           "[EEW #1] 存在しない震源名 | M:? | I:3 | D:Very shallow",
           "EEW unknown name/M, very shallow");
  unk.magnitudeOver10 = true;
  unk.depthVeryShallow = false;
  unk.depthOver500 = true;
  expectEq(lines(r.renderEew(unk, opt)),
           "[EEW #1] 存在しない震源名 | M:>10.0 | I:3 | D:>500km",
           "EEW M>10 D>500");

  // Test marking: every line prefixed, flag set for splitter.
  RenderOptions test_opt;
  test_opt.is_test = true;
  auto tm = r.renderEew(unk, test_opt);
  expectTrue(tm.is_test, "test flag");
  expectEq(lines(tm), "[[TEST]] [EEW #1] 存在しない震源名 | M:>10.0 | I:3 | D:>500km",
           "test prefix on line");
  {
    std::vector<std::string> long_lines = {std::string(300, 'x')};
    long_lines[0] = "[[TEST]] " + long_lines[0];
    auto chunks = split_for_transport(long_lines, 200, true);
    bool all = chunks.size() > 1;
    for (auto& c : chunks) all &= c.rfind("[[TEST]] ", 0) == 0;
    expectTrue(all, "[[TEST]] on every chunk");
  }

  // ---- EQ (handle_eq lines 2233-2323)
  EqReport eq;
  eq.event_id = "eq-1";
  eq.time_display = "2026/12/13 05:52:10";
  eq.hypocenter_name_jp = "千葉県北東部";
  eq.magnitude = 6.1;
  eq.depth_km = 40;
  eq.latitude = 35.6;
  eq.longitude = 140.1;
  eq.max_scale = 50;
  eq.points = {{"千葉県", "", 50}, {"東京都", "", 40}};
  eq.domestic_tsunami = "None";
  opt.include_map_url = true;
  expectEq(lines(r.renderEq(eq, opt)),
           "[[EARTHQUAKE]] 2026/12/13 05:52 Northeastern, CHIBA [FINAL]\n"
           "[EQ] Northeastern, CHIBA | M:6.1 | I:5+ | D:40km | (35.6N, 140.1E)\n"
           "[EQ] Epicenter Map URL https://jpeqtx.github.io/map/map.html?"
           "lat=35.6&lng=140.1&type=ep&mag=6.1\n"
           "[EQ] Max:CHIBA I:5+\n"
           "[EQ] FELT AREA: CHIBA 5+ | TOKYO 4\n"
           "[EQ] NO TSUNAMI THREAT",
           "EQ final full form");
  eq.correction = true;
  eq.domestic_tsunami = "";
  opt.include_map_url = false;
  auto eqc = r.renderEq(eq, opt);
  expectTrue(eqc.lines[0].text.find("<CORRECTION>") != std::string::npos,
             "EQ correction tag line 2220");
  expectTrue(eqc.is_update, "EQ correction is update");
  EqReport prelim;
  prelim.time_display = "2026/12/13 05:52";
  prelim.max_scale = 30;
  expectEq(lines(r.renderEq(prelim, opt)),
           "[[EARTHQUAKE]] 2026/12/13 05:52 Undetermined [PRELIM]\n"
           "[EQ] Undetermined | M:? | I:3 | D:?",
           "EQ prelim incomplete (lines 2189, 2222)");
  EqReport eq_cancel;
  eq_cancel.cancelled = true;
  eq_cancel.hypocenter_name_jp = "千葉県北東部";
  expectEq(lines(r.renderEq(eq_cancel, opt)),
           "[[EARTHQUAKE]] <CANCELLED> Northeastern, CHIBA",
           "EQ cancelled line 2170");

  // ---- tsunami first issue (lines 1605-1618, no space after bracket)
  TsunamiReport ts;
  ts.now_display = "2026/12/13 05:55";
  ts.hypocenter_name_jp = "千葉県北東部";
  ts.magnitude = 7.0;
  ts.areas = {{"東京湾", "Warning", "3", "", true},
              {"相模湾", "Advisory", "高い", "到達済み", false}};
  expectEq(lines(r.renderTsunami(ts, opt)),
           "[[TSUNAMI WR]] 2026/12/13 05:55 | Northeastern, CHIBA | M:7\n"
           "[TSUNAMI WARNING] Tokyo Bay (Height 3 m | Arrival Immediate)\n"
           "[TSUNAMI ADVISORY] Sagami Bay (Height High | Already arrived)",
           "tsunami first issue");
  // Upgrade + downgrade + lifted (lines 1622-1640, space after bracket)
  TsunamiReport ts2;
  ts2.areas = {{"東京湾", "MajorWarning", "", "", false},
               {"相模湾", "Advisory", "", "", false}};
  ts2.prev_grades = {{"東京湾", "Warning"},
                     {"相模湾", "Warning"},
                     {"宮城県沖", "Advisory"}};
  auto ts2m = r.renderTsunami(ts2, opt);
  expectEq(lines(ts2m),
           "[U/G: MAJOR TSUNAMI WARNING] Tokyo Bay\n"
           "[D/G: TSUNAMI ADVISORY] Sagami Bay\n"
           "[TSUNAMI WR] <LIFTED> Off MIYAGI\n"
           "[MAJOR TSUNAMI WARNING] Tokyo Bay\n"
           "[TSUNAMI ADVISORY] Sagami Bay",
           "tsunami U/G D/G lifted");
  expectTrue(ts2m.is_update, "tsunami transition is update");
  TsunamiReport ts_cancel;
  ts_cancel.cancelled = true;
  expectEq(lines(r.renderTsunami(ts_cancel, opt)),
           "[[TSUNAMI WR]] <ALL LIFTED>", "tsunami all lifted line 1580");

  // ---- weather changes (_send_weather_messages line 4118)
  // Epochs: JST 2026/12/13 05:52 = 1797108720, 04:10 = 1797102600.
  AreaSendChange change;
  change.areaCode = 130010;  // 東京地方 -> Tokyo Region, TOKYO / 130000
  change.warningKinds = {{3, 1797102600, 0}};
  change.maxLevel = 3;
  auto wx = r.renderWeatherChanges({change}, 1797108720, opt);
  expectEq(lines(wx),
           "[[WEATHER WARNING]] 2026/12/13 05:52\n"
           "[WX] <Lv.3> Tokyo Region, TOKYO (Heavy Rain since 04:10)\n"
           "[WX] Warning Info URL https://www.jma.go.jp/bosai/warning/"
           "#area_type=offices&area_code=130000",
           "weather level 3 form");
  expectTrue(wx.lines[0].priority == 5 && wx.lines[1].priority == 5,
             "weather header/body priorities 5/5");
  // Upgrade 03 -> 33 (lines 4211-4252): same English name, so the
  // old level is found by name: U/G tag, L:3->5, EMERGENCY.
  change.warningKinds = {{33, 1797102600, 0}};
  change.oldWarningKinds = {{3, 1797098400, 0}};
  change.maxLevel = 5;
  auto wxu = r.renderWeatherChanges({change}, 1797108720, opt);
  expectEq(wxu.lines[1].text,
           "[WX] <U/G Lv.5 EMERGENCY> Tokyo Region, TOKYO "
           "(L:3->5 Heavy Rain since 04:10)",
           "weather upgrade form");
  expectTrue(wxu.is_update && wxu.lines[1].priority == 5,
             "weather upgrade update/priority");
  // Python quirk kept: 03 -> 43 changes the English name to
  // "Heavy Rain (Urgent)", so neither code nor name matches the old
  // snapshot and no U/G/L:3->4 is produced (lines 4187-4221).
  change.warningKinds = {{43, 1797102600, 0}};
  change.maxLevel = 4;
  expectEq(r.renderWeatherChanges({change}, 1797108720, opt).lines[1].text,
           "[WX] <Lv.4 URGENT> Tokyo Region, TOKYO "
           "(Heavy Rain (Urgent) since 04:10)",
           "weather 03->43 Python name-mismatch quirk");
  // Special warning + unknown kind code (line 4170 UNK form).
  change.warningKinds = {{33, 1797102600, 0}, {99, 1797102600, 0}};
  change.oldWarningKinds = {};
  change.maxLevel = 5;
  auto wxe = r.renderWeatherChanges({change}, 1797108720, opt);
  expectEq(wxe.lines[1].text,
           "[WX] <Lv.5 EMERGENCY> Tokyo Region, TOKYO "
           "(Heavy Rain since 04:10 | L:1 UNK ADVISORY (code:99) "
           "since 04:10)",
           "weather emergency + unknown kind marker");
  // No-change tag (line 4257).
  change.warningKinds = {{3, 1797102600, 0}};
  change.oldWarningKinds = {{3, 1797102600, 0}};
  expectEq(r.renderWeatherChanges({change}, 1797108720, opt).lines[1].text,
           "[WX] <N/C Lv.3> Tokyo Region, TOKYO "
           "(Heavy Rain since 04:10)",
           "weather N/C form");
  // Unknown area: marker, not dropped.
  change.areaCode = 999999;
  change.oldWarningKinds = {};
  expectTrue(r.renderWeatherChanges({change}, 1797108720, opt)
                     .lines[1]
                     .text.find("(code 999999)") != std::string::npos,
             "weather unknown area code display");

  // Weather lifted / downgrade (_send_lifted_messages_if_ready 4301).
  WeatherLiftedArea lifted;
  lifted.area_code = 130010;
  lifted.items = {{3, 1797102600, false, std::nullopt}};
  expectEq(lines(r.renderWeatherLifted({lifted}, opt)),
           "[[WEATHER WARNING]] 2026/12/13 05:52\n"
           "[WX] <LIFTED> Tokyo Region, TOKYO "
           "(L:3->1 Heavy Rain since 04:10)",
           "weather lifted form");
  lifted.items = {{33, 1797102600, true, 43}};
  lifted.current_max_level = 4;
  expectEq(lines(r.renderWeatherLifted({lifted}, opt)),
           "[[WEATHER WARNING]] 2026/12/13 05:52\n"
           "[WX] <D/G Lv.4> Tokyo Region, TOKYO "
           "(L:5->4 Heavy Rain since 04:10)\n"
           "[WX] Warning Info URL https://www.jma.go.jp/bosai/warning/"
           "#area_type=offices&area_code=130000",
           "weather downgrade to urgent + URL");
  lifted.items = {{3, 1797102600, true, 10}};
  lifted.current_max_level = 2;
  expectEq(lines(r.renderWeatherLifted({lifted}, opt)),
           "[[WEATHER WARNING]] 2026/12/13 05:52\n"
           "[WX] <LIFTED D/G> Tokyo Region, TOKYO "
           "(L:3->2 Heavy Rain since 04:10)",
           "weather downgrade to advisory");

  // ---- volcano (_send_volcano_messages line 4762)
  VolcanoReport vol;
  vol.volcano_name_jp = "桜島";
  vol.level = 3;
  vol.old_level = 2;
  vol.condition = VolcanoReport::Condition::kRaise;
  vol.warning_type_jp = "噴火警報（火口周辺）";  // full-width parens
  vol.issued_time = "05:52";
  vol.now_display = "2026/12/13 05:52";
  expectEq(lines(r.renderVolcano(vol, opt)),
           "[[VOLCANO WR]] 2026/12/13 05:52 | Mt. Sakurajima | Level 3\n"
           "[VOLCANO] <U/G Lv.3 DO NOT APPROACH VOLCANO> "
           "Mt. Sakurajima (L:2->3 Eruption Warning (Crater Vicinity) "
           "since 05:52)\n"
           "[VOLCANO] Info URL https://www.jma.go.jp/bosai/volcano/",
           "volcano upgrade form");
  vol.condition = VolcanoReport::Condition::kLower;
  vol.level = 2;
  vol.old_level = 3;
  expectTrue(r.renderVolcano(vol, opt).lines[1].text.find("<LIFTED D/G>") !=
                 std::string::npos,
             "volcano lower to 2 lifted D/G line 4786");
  VolcanoLifted vl;
  vl.volcano_name_jp = "桜島";
  vl.items = {{3, 1, "05:52"}};
  expectEq(lines(r.renderVolcanoLifted(vl, opt)),
           "[[VOLCANO WR]] 2026/12/13 05:52 | Mt. Sakurajima\n"
           "[VOLCANO] <LIFTED> Mt. Sakurajima "
           "(L:3->1 Eruption Warning since 05:52)",
           "volcano lifted line 4893");
  vl.items = {{4, 3, ""}};
  expectEq(lines(r.renderVolcanoLifted(vl, opt)),
           "[[VOLCANO WR]] 2026/12/13 05:52 | Mt. Sakurajima\n"
           "[VOLCANO] <D/G Lv.3> Mt. Sakurajima (L:4->3 Eruption Warning)",
           "volcano downgrade lifted form");
  // First report / no-change: no redundant L:n in parentheses
  // (2026-12-17); the <Lv.n>/<N/C Lv.n> tag carries the level.
  vol.volcano_name_jp = "桜島";
  vol.condition = VolcanoReport::Condition::kNew;
  vol.old_level = 0;
  vol.level = 3;
  expectTrue(r.renderVolcano(vol, opt).lines[1].text.find(
                 "(Eruption Warning (Crater Vicinity) since 05:52)") !=
                 std::string::npos,
             "volcano first report drops L:n");
  vol.condition = VolcanoReport::Condition::kContinue;
  vol.old_level = 3;
  expectTrue(r.renderVolcano(vol, opt).lines[1].text.find(
                 "<N/C Lv.3") != std::string::npos &&
                 r.renderVolcano(vol, opt).lines[1].text.find("(L:") ==
                     std::string::npos,
             "volcano N/C drops L:n");
  vol.volcano_name_jp = "存在しない火山";
  vol.condition = VolcanoReport::Condition::kNew;
  vol.old_level = 0;
  expectTrue(r.renderVolcano(vol, opt).lines[0].text.find("存在しない火山") !=
                 std::string::npos,
             "volcano unknown name Japanese");

  // ---- typhoon (_fetch_typhoon_info summary 5635, header 5744)
  TyphoonReport ty;
  ty.number = "7";
  ty.name = "LAN";
  ty.pressure_hpa = "950";
  ty.max_wind_ms = "40";
  ty.gust_ms = "60";
  ty.storm_axes = {{"北東", 200}, {"南西", 150}};
  ty.gale_axes = {{"全域", 400}};
  ty.latitude = 25.0;
  ty.longitude = 135.0;
  ty.direction_jp = "北北西";
  ty.speed_kmh = "20";
  ty.update_display = "2026/12/13 05:00";
  ty.transition = TyphoonReport::Transition::kNewBirth;
  ty.transition_since = "2026/12/13 05:00";
  opt.include_map_url = true;
  expectEq(lines(r.renderTyphoons({ty}, "2026/12/13 06:00", opt)),
           "[[TYPHOON INFO]] 2026/12/13 06:00 (Q.3h)\n"
           "[TY No.7] LAN <NEW BIRTH> since 2026/12/13 05:00\n"
           "[TY No.7] LAN | Central Pressure:950hPa | "
           "Max Sustained Winds:40m/s(Gust 60m/s) | "
           "Storm:NE 200km, SW 150km | Gale:All 400km | "
           "Position:(25.0N, 135.0E) | Movement:NNW 20km/h | "
           "Update:2026/12/13 05:00\n"
           "[TY No.7] Position Map URL https://jpeqtx.github.io/map/"
           "map.html?lat=25.0&lng=135.0&storm=150&gale=400&dir=NNW&"
           "spd=20&type=ty",
           "typhoon summary + birth + map");
  ty.transition = TyphoonReport::Transition::kExtratropical;
  opt.include_map_url = false;
  expectTrue(r.renderTyphoons({ty}, "2026/12/13 06:00", opt)
                     .lines[1]
                     .text ==
                 "[TY No.7] LAN <LIFTED> DOWNGRADED TO EXTRATROPICAL CYCLONE",
             "typhoon extratropical downgrade line 5905");

  // ---- river (_send_river_flood_messages line 5216)
  RiverReport river;
  river.river_name_jp = "荒川";
  river.pref_jp = "福島県";
  river.level = 4;
  river.old_level = 3;
  river.issued_time = "05:52";
  expectEq(lines(r.renderRiver(river, opt)),
           "[[RIVER FLOOD]] 2026/12/13 05:52\n"
           "[WX] <U/G Lv.4 URGENT> Ara River, FUKUSHIMA "
           "(L:3->4 Flood since 05:52)\n"
           "[WX] Flood Info URL https://www.jma.go.jp/bosai/flood/",
           "river upgrade, same-name disambiguated");
  river.level = 3;
  river.old_level = 4;
  expectTrue(r.renderRiver(river, opt).lines[1].text.find(
                 "<D/G Lv.3 WARNING>") != std::string::npos,
             "river downgrade form");
  RiverLifted rl;
  rl.river_name_jp = "天塩川";
  rl.old_level = 3;
  rl.new_level = 2;
  rl.issued_time = "05:52";
  expectEq(lines(r.renderRiverLifted(rl, opt)),
           "[[RIVER FLOOD]] 2026/12/13 05:52\n"
           "[WX] <LIFTED D/G> Teshio River, HOKKAIDO "
           "(L:3->2 Flood since 05:52)",
           "river lifted D/G line 5321");
  rl.new_level = 1;
  expectTrue(r.renderRiverLifted(rl, opt).lines[1].text.find("<LIFTED>") !=
                 std::string::npos,
             "river lifted form");
  // River first report / no-change: no redundant L:n.
  river.river_name_jp = "荒川";
  river.pref_jp = "福島県";
  river.level = 3;
  river.old_level = 0;
  expectTrue(r.renderRiver(river, opt).lines[1].text.find(
                 "(Flood since 05:52)") != std::string::npos,
             "river first report drops L:n");
  river.old_level = 3;
  expectTrue(r.renderRiver(river, opt).lines[1].text.find(
                 "<N/C Lv.3") != std::string::npos &&
                 r.renderRiver(river, opt).lines[1].text.find("(L:") ==
                     std::string::npos,
             "river N/C drops L:n");
  river.river_name_jp = "存在しない川";
  river.pref_jp = "";
  expectTrue(r.renderRiver(river, opt).lines[1].text.find("存在しない川") !=
                 std::string::npos,
             "river unknown name Japanese");

  // ---- keys: empty without hints, exact dcr form with hints
  KeyHints hints;
  expectTrue(eewKeys(ev, hints).content_key.empty() &&
                 eewKeys(ev, hints).missing[0] != '\0',
             "EEW key empty + reason");
  hints.utc_day = 13;
  hints.utc_hour = 20;
  hints.utc_minute = 52;
  hints.epicenter_code = 906;
  hints.magnitude_code = 61;
  hints.intensity_upper = 5;
  auto ek = eewKeys(ev, hints);
  expectEq(ek.content_key, "dc1|13/20:52|ep906|ma61|ul5",
           "EEW content key dcr form");
  expectEq(ek.subject_key, "dc1|13/20:52|ep906", "EEW subject key");
  KeyHints wh;
  wh.utc_month = 12;
  wh.utc_day = 13;
  wh.utc_hour = 20;
  wh.utc_minute = 52;
  wh.area_class = 1;
  wh.sites = {{3, 12345}};
  expectEq(weatherKeys(wh).content_key, "dc10|12/13 20:52|ar1|ww3:12345",
           "weather content key dcr form");
  expectEq(weatherKeys(wh).subject_key, "dc10|ar1|pl12345",
           "weather subject key");
  expectTrue(typhoonKeys(KeyHints{}).content_key.empty(),
             "typhoon key empty without hints");

  // ---- degraded dictionary: markers, fixed forms still render
  NetRenderer degraded(nullptr);
  expectEq(lines(degraded.renderEew(ev, opt)),
           "[EEW] <CANCELLED>", "degraded cancel still renders");
  EewEvent dev;
  dev.serial = 1;
  dev.hypocenterName = "千葉県北東部";
  dev.maxScale = 40;
  expectEq(lines(degraded.renderEew(dev, opt)),
           "[EEW #1] 千葉県北東部 | M:? | I:4 | D:?",
           "degraded dict marker form");

  // Guard: no rendered line above may contain Japanese.
  expectTrue(!contains_japanese(lines(m1)), "guard clean EEW");


  // ---- tornado advisory normalization (2026-12-18 screenshot)
  {
    std::string en; uint32_t office = 0;
    expectTrue(weatherAreaNameEn(500000, en, office) && en == "AKITA" &&
                   office == 50000,
               "tornado 7-digit office code 0500000 -> AKITA");
    expectTrue(weatherAreaNameEn(50000, en, office) && en == "AKITA",
               "tornado office code 050000 -> AKITA");
    expectTrue(weatherAreaNameEn(500100, en, office) &&
                   en == "Coastal AKITA" && office == 50000,
               "tornado 7-digit subdivision -> Coastal AKITA");
    auto tor = renderTornadoAdvisory(500000, "2026/12/18 01:23",
                                     "02:30", false);
    expectEq(lines(tor),
             "[[TORNADO ADVISORY]] 2026/12/18 01:23\n"
             "[WX] <Lv.3> AKITA (Tornado advisory since 01:23) | "
             "Valid until 02:30",
             "tornado normalized form");
    expectTrue(tor.cross.facets.size() == 1 &&
                   tor.cross.facets[0].subject == "wx|50000|tornado" &&
                   tor.cross.facets[0].value == "3",
               "tornado cross identity matches Dc10 Ww22");
    auto sight = renderTornadoAdvisory(500000, "2026/12/18 01:23",
                                       "02:30", true);
    expectTrue(sight.lines[1].text.find("sighting reported") !=
                       std::string::npos &&
                   sight.cross.facets.size() == 2,
               "tornado sighting facet emits as update");
    CrossArbiter arb;
    expectTrue(arb.offer(CrossSource::kSatellite, tor.cross, false,
                         1000).emit,
               "tornado first arrival emits");
    expectTrue(!arb.offer(CrossSource::kNetwork, tor.cross, false,
                          1001).emit,
               "tornado JMA copy after DCR suppressed");
    expectTrue(arb.offer(CrossSource::kNetwork, sight.cross, true,
                         1002).emit,
               "tornado sighting after DCR still emits");
  }

  std::printf("net_render tests: %d checks, %d failures\n", g_checks,
              g_failures);
  return g_failures ? 1 : 0;
}

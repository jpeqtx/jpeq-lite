#pragma once
// test_all.hpp -- `testall` serial command pattern set (portable
// C++17, no Arduino).  YNGMT order 2026-12-14: in LoRa testing,
// transmit example sentences of ALL patterns.
//
// Every pattern is built by feeding a synthetic input through the
// real rendering pipeline (core Renderer for MT43/MT44, NetRenderer
// for the network forms) -- no hardcoded English sentences -- so a
// testall run exercises rendering, the " | " delimiter, the source
// tag and the 200-byte split exactly as live traffic does.  The
// synthetic inputs carry the same code values as the regression
// examples (jpeq/dcr-dict-build/regression-examples.md, 20 cases);
// only the display times are taken from `now_epoch` so the received
// examples are fresh instead of stale.  The scheduled-test status
// line is supplied by the caller (the sketch builds it with the
// same build_test_message() the [[SCH_TX]] schedule uses, so the
// status form is unchanged; the host test supplies a sample).
//
// Queueing, pacing, abort and logging live in the sketch +
// Pipeline::offer_test_pattern(): all chunks queue at normal
// priority (kind normal), so normal pacing applies (5 s split gap
// inside a line, TX_PACING_NORMAL_MS tail after it) and an urgent
// EEW/J-ALERT chunk preempts; the sketch additionally aborts the
// remaining testall chunks when urgent traffic is held, mirroring
// pacetest.  Chunks are LoRa-only (no MQTT/Discord copy), like
// pacetest, so the receiving node counts LoRa reception only.

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#if __has_include("jpeq_lite/render.hpp")
#include "jpeq_lite/render.hpp"
#else
#include "vendor/jpeq_lite/render.hpp"
#endif
#if __has_include("jpeq_lite/net_render.h")
#include "jpeq_lite/net_render.h"
#else
#include "vendor/jpeq_lite/net_render.h"
#endif

namespace jpeq_lite_integration {

struct TestAllPattern {
  std::string name;                  // log label, e.g. "DC1-EEW"
  std::vector<std::string> lines;    // rendered lines (pre-tag)
  std::string source_tag;            // "DCR"/"JMA"/"P2P"/"WFX"/"" 
  // True when this form carries the " | " item delimiter.  False
  // for forms whose settled shape has no item list (single-line
  // lifted/cancel forms, Dc3/Dc4/Dc10/Dc11 parenthesis forms,
  // MT44 J-ALERT lines) and for the two documented delimiter
  // exceptions: typhoon detail lines and the [[SCH_TX]] status
  // form (YNGMT 2026-12-14).
  bool delimiter_expected = false;
};

// Build all 25 patterns in transmission order:
//   MT43 x17, MT44 x3, network x5.
inline std::vector<TestAllPattern> build_test_all_patterns(
    const jpeq_lite::Renderer& renderer,
    const jpeq_lite::NetRenderer& net_renderer,
    const std::string& sch_tx_text, int64_t now_epoch) {
  using jpeq_lite::Spec;
  std::vector<TestAllPattern> out;
  const std::string now = jpeq_lite::formatJst(now_epoch, true);
  const std::string since = jpeq_lite::formatJst(now_epoch - 300, false);
  const std::string arrival =
      jpeq_lite::formatJst(now_epoch + 1800, false);

  auto sat = [&](const char* name, const Spec& spec, bool delim) {
    out.push_back(
        {name, renderer.render(spec), "DCR", delim});
  };

  // ---- MT43 (regression-example code values) --------------------
  {  // DC1-EEW
    Spec s; s.kind = "mt43_eew"; s.rc = 1; s.dc = 1; s.it = 0;
    s.time = now; s.epicenter = 906; s.magnitude = 6.5;
    s.depth_km = 40; s.intensity_upper = 7;
    s.has_regions = true; s.regions = {57, 58}; s.notice = 201;
    sat("DC1-EEW", s, true);
  }
  {  // DC1-CANCEL (previous summary quoted, as the pipeline does)
    Spec s; s.kind = "mt43_eew"; s.rc = 1; s.dc = 1; s.it = 2;
    s.previous = "Off the west Coast of Sakhalin | M:6.5 | I:5+";
    sat("DC1-CANCEL", s, true);
  }
  {  // DC2-HYPOCENTER
    Spec s; s.kind = "mt43_hypocenter"; s.rc = 3; s.dc = 2; s.it = 0;
    s.time = now; s.epicenter = 906; s.magnitude = 6.5;
    s.depth_km = 40; s.latitude = "50.0"; s.latitude_hemisphere = 0;
    s.longitude = "142.0"; s.longitude_hemisphere = 0;
    sat("DC2-HYPOCENTER", s, true);
  }
  {  // DC3-INTENSITY (no item delimiter in this form)
    Spec s; s.kind = "mt43_intensity"; s.rc = 3; s.dc = 3; s.it = 0;
    s.time = now; s.prefecture = 1; s.intensity = 4;
    sat("DC3-INTENSITY", s, false);
  }
  {  // DC4-NANKAI (headline kept as Japanese original, fixed frame)
    Spec s; s.kind = "mt43_nankai"; s.rc = 2; s.dc = 4; s.it = 0;
    s.time = now; s.info = 1; s.page = 1; s.pages = 1;
    s.headline_ja = "南海トラフ地震臨時情報（調査中）";
    sat("DC4-NANKAI", s, false);
  }
  {  // DC5-TSUNAMI (major warning + notice 121)
    Spec s; s.kind = "mt43_tsunami"; s.rc = 1; s.dc = 5; s.it = 0;
    s.time = now; s.warning = 4; s.region = 101; s.height = 3;
    s.arrival = arrival; s.notice = 121;
    sat("DC5-TSUNAMI", s, true);
  }
  {  // DC5-LIFTED (single-line all-lifted form)
    Spec s; s.kind = "mt43_tsunami"; s.rc = 2; s.dc = 5; s.it = 2;
    sat("DC5-LIFTED", s, false);
  }
  {  // DC6-NW-PACIFIC
    Spec s; s.kind = "mt43_nw_pacific_tsunami"; s.rc = 2; s.dc = 6;
    s.it = 0; s.time = now; s.potential = 2; s.region = 2;
    s.height = 2; s.arrival_special = "31:63";
    sat("DC6-NW-PACIFIC", s, true);
  }
  {  // DC8-VOLCANO-ASO (2026-12-08 Aso eruption, real example)
    Spec s; s.kind = "mt43_volcano"; s.rc = 2; s.dc = 8; s.it = 0;
    s.time = now; s.volcano = 503; s.warning = 52;
    s.has_municipalities = true;
    s.municipalities = {4321400, 4342800, 4343300};
    s.prefecture = 43;
    sat("DC8-VOLCANO-ASO", s, true);
  }
  {  // DC8-CORRECTION
    Spec s; s.kind = "mt43_volcano"; s.rc = 2; s.dc = 8; s.it = 1;
    s.time = now; s.volcano = 503; s.warning = 12;
    s.has_municipalities = true;
    s.municipalities = {4321400, 4342800, 4343300};
    s.prefecture = 43;
    sat("DC8-CORRECTION", s, true);
  }
  {  // DC9-ASHFALL (2026-12-08 Aso, real example)
    Spec s; s.kind = "mt43_ashfall"; s.rc = 2; s.dc = 9; s.it = 0;
    s.time = now; s.volcano = 503; s.type = 1; s.phenomenon = 1;
    s.hours = 1; s.has_municipalities = true;
    s.municipalities = {4321400}; s.prefecture = 43;
    sat("DC9-ASHFALL", s, true);
  }
  {  // DC10-WEATHER-SPECIAL (heavy-rain special warning; the
     // body is the parenthesis form, no item delimiter)
    Spec s; s.kind = "mt43_weather"; s.rc = 2; s.dc = 10; s.it = 0;
    s.time = now; s.region = 430000; s.subcategory = 2; s.state = 1;
    s.old_level = 4; s.level = 5; s.since = since;
    sat("DC10-WEATHER-SPECIAL", s, false);
  }
  {  // DC10-RECORD-RAIN (record-breaking heavy rain)
    Spec s; s.kind = "mt43_weather"; s.rc = 2; s.dc = 10; s.it = 0;
    s.time = now; s.region = 430000; s.subcategory = 21; s.state = 1;
    s.old_level = 4; s.level = 4; s.since = since;
    sat("DC10-RECORD-RAIN", s, false);
  }
  {  // DC11-FLOOD (parenthesis form, no item delimiter)
    Spec s; s.kind = "mt43_flood"; s.rc = 2; s.dc = 11; s.it = 0;
    s.time = now; s.region = 890909000100LL; s.level_code = 4;
    s.level = 5; s.since = since;
    sat("DC11-FLOOD", s, false);
  }
  {  // DC12-TYPHOON (detail line keeps the old "|" form:
     // documented delimiter exception)
    Spec s; s.kind = "mt43_typhoon"; s.rc = 3; s.dc = 12; s.it = 0;
    s.time = now; s.number = 12; s.name = "EXAMPLE";
    s.reference_time = 1; s.scale = 1; s.intensity = 2;
    s.pressure_hpa = 950; s.wind_ms = 45;
    s.latitude = "25.0"; s.longitude = "130.0";
    s.movement = "NNE 20km/h";
    sat("DC12-TYPHOON", s, false);
  }
  {  // DC14-MARINE
    Spec s; s.kind = "mt43_marine"; s.rc = 3; s.dc = 14; s.it = 0;
    s.time = now; s.warning = 22; s.region = 5100;
    sat("DC14-MARINE", s, true);
  }
  {  // MT43-TEST-RC7 (training/test form: renderer prefixes
     // [[TEST]] itself)
    Spec s; s.kind = "mt43_volcano"; s.rc = 7; s.dc = 8; s.it = 0;
    s.time = now; s.volcano = 503; s.warning = 52;
    s.has_municipalities = true; s.municipalities = {4321400};
    s.prefecture = 43;
    sat("MT43-TEST-RC7", s, true);
  }

  // ---- MT44 ------------------------------------------------------
  {  // MT44-J-ALERT-MISSILE (no item delimiter in this form)
    Spec s; s.kind = "mt44_j_alert"; s.a1 = 1; s.country = 111;
    s.provider = 2; s.hazard = 8; s.instruction = 128;
    s.has_prefectures = true; s.prefectures = {1}; s.time = now;
    sat("MT44-J-ALERT-MISSILE", s, false);
  }
  {  // MT44-L-ALERT-FLOOD
    Spec s; s.kind = "mt44_l_alert"; s.a1 = 1; s.country = 111;
    s.provider = 4; s.hazard = 68; s.severity = 2;
    s.instruction = 513; s.prefecture = 43;
    s.has_municipalities = true; s.municipalities = {4321400};
    s.time = now;
    sat("MT44-L-ALERT-FLOOD", s, true);
  }
  {  // MT44-TEST-A1-0 (test form: renderer prefixes [[TEST]])
    Spec s; s.kind = "mt44_test"; s.a1 = 0; s.country = 111;
    s.provider = 2; s.instruction = 136; s.prefecture = 1;
    s.time = now;
    sat("MT44-TEST-A1-0", s, false);
  }

  // ---- Network forms (NetRenderer, is_test so every line and
  // transport chunk carries [[TEST]]; map/URL lines excluded --
  // they are not among the ordered patterns) ---------------------
  jpeq_lite::RenderOptions opt;
  opt.is_test = true;
  opt.include_map_url = false;
  auto net = [&](const char* name, const jpeq_lite::NetMessage& msg,
                 bool delim) {
    TestAllPattern p;
    p.name = name;
    for (const auto& line : msg.lines) p.lines.push_back(line.text);
    p.source_tag = msg.source_tag;
    p.delimiter_expected = delim;
    out.push_back(std::move(p));
  };
  {  // NET-EEW (P2PQuake form, serial 1; same hypocenter as the
     // existing eewtest serial command)
    jpeq_lite::EewEvent ev;
    ev.code = 562;
    ev.eventId = "testall-eew";
    ev.serial = 1;
    ev.hypocenterName = "千葉県北西部";
    ev.magnitude = 5.0;
    ev.depthKm = 50.0;
    ev.latitude = 35.7;
    ev.longitude = 139.9;
    ev.originTimeDisplay = now;
    ev.originTimeKey = now;
    ev.areas.push_back({"千葉県", 40, 45});
    ev.maxScale = 45;
    net("NET-EEW", net_renderer.renderEew(ev, opt), true);
  }
  {  // NET-EARTHQUAKE (P2PQuake 551 form; source tag P2P as in
     // handle_network_eq)
    jpeq_lite::EqReport eq;
    eq.event_id = "testall-eq";
    eq.time_display = now;
    eq.hypocenter_name_jp = "千葉県北西部";
    eq.magnitude = 5.0;
    eq.depth_km = 50.0;
    eq.latitude = 35.7;
    eq.longitude = 139.9;
    eq.max_scale = 45;
    eq.points.push_back({"千葉県", "千葉市", 45});
    eq.domestic_tsunami = "None";
    eq.no_tsunami_threat = true;
    auto msg = net_renderer.renderEq(eq, opt);
    msg.source_tag = "P2P";
    net("NET-EARTHQUAKE", msg, true);
  }
  {  // NET-WEATHER (JMA form; two kinds so the combined body
     // carries the " | " delimiter; the Warning Info URL line is
     // part of this form and is kept)
    jpeq_lite::AreaSendChange change;
    change.areaCode = 430020;  // Aso Region KUMAMOTO
    change.warningKinds = {{33, now_epoch - 300, now_epoch},
                           {39, now_epoch - 300, now_epoch}};
    change.oldWarningKinds = {{3, now_epoch - 3600, now_epoch},
                              {9, now_epoch - 3600, now_epoch}};
    change.upgrade = true;
    change.maxLevel = 5;
    net("NET-WEATHER",
        net_renderer.renderWeatherChanges({change}, now_epoch, opt),
        true);
  }
  {  // NET-TYPHOON (JMA form; summary line keeps the old "|"
     // form: documented delimiter exception)
    jpeq_lite::TyphoonReport ty;
    ty.number = "12";
    ty.name = "EXAMPLE";
    ty.pressure_hpa = "950";
    ty.max_wind_ms = "45";
    ty.gust_ms = "60";
    ty.storm_axes = {{"全域", 90}};
    ty.gale_axes = {{"全域", 220}};
    ty.latitude = 25.0;
    ty.longitude = 130.0;
    ty.direction_jp = "北北東";
    ty.speed_kmh = "20";
    ty.update_display = now;
    net("NET-TYPHOON", net_renderer.renderTyphoons({ty}, now, opt),
        false);
  }
  {  // NET-SCH-TX (scheduled test report; status form unchanged,
     // no source tag and no " | " delimiter, as transmitted by
     // the schedule; offer_test_pattern adds the [[TEST]] prefix)
    out.push_back({"NET-SCH-TX", {sch_tx_text}, "", false});
  }
  return out;
}

}  // namespace jpeq_lite_integration

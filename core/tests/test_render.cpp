// Host tests for the C++17 rendering core.
// Usage: test_render <dcr_dict.bin> <jpeq_dict.bin>
// Exit code 0 iff every check passes; counts are printed at the end.

#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "jpeq_lite/dictionary.hpp"
#include "jpeq_lite/render.hpp"
#include "regression_cases.hpp"

using namespace jpeq_lite;

static int g_pass = 0, g_fail = 0;

static void check(bool ok, const std::string& what) {
  if (ok) { ++g_pass; }
  else { ++g_fail; std::printf("FAIL: %s\n", what.c_str()); }
}
static bool contains(const std::vector<std::string>& lines,
                     const std::string& needle) {
  for (const auto& l : lines)
    if (l.find(needle) != std::string::npos) return true;
  return false;
}
static bool any_japanese(const std::vector<std::string>& lines) {
  for (const auto& l : lines)
    if (contains_japanese(l)) return true;
  return false;
}
static std::vector<uint8_t> read_file(const char* path) {
  std::ifstream in(path, std::ios::binary);
  return std::vector<uint8_t>(std::istreambuf_iterator<char>(in),
                              std::istreambuf_iterator<char>());
}

int main(int argc, char** argv) {
  if (argc < 3) {
    std::printf("usage: %s <dcr_dict.bin> <jpeq_dict.bin>\n", argv[0]);
    return 2;
  }
  std::vector<uint8_t> dcr_bytes = read_file(argv[1]);
  std::vector<uint8_t> jpeq_bytes = read_file(argv[2]);
  Dictionary dcr, jpeq;
  std::string err;
  check(dcr.load(dcr_bytes.data(), dcr_bytes.size(), true, &err),
        "dcr dictionary loads with CRC: " + err);
  check(jpeq.load(jpeq_bytes.data(), jpeq_bytes.size(), true, &err),
        "jpeq dictionary loads with CRC: " + err);
  check(dcr.entry_count() == 5104, "dcr entry count 5104");
  check(jpeq.entry_count() == 5485, "jpeq entry count 5485");
  check(dcr.namespace_name() == "dcr", "dcr namespace");
  // Corrupt copy must be rejected, not crash.
  {
    std::vector<uint8_t> bad = dcr_bytes;
    bad[bad.size() / 2] ^= 0xFF;
    Dictionary d;
    check(!d.load(bad.data(), bad.size(), true, &err),
          "corrupted dictionary rejected by CRC");
  }
  // jpeq dictionary: Japanese key -> English value; river aux kept.
  {
    auto e = jpeq.find_key("pref/\xe5\x8c\x97\xe6\xb5\xb7\xe9\x81\x93");
    check(e && e->en == "HOKKAIDO", "jpeq pref lookup by Japanese key");
    auto river = jpeq.find_key(
        "river_names/\xe8\x8d\x92\xe5\xb7\x9d\xef\xbc\x88\xe7\xa6\x8f\xe5\xb3"
        "\xb6\xe7\x9c\x8c\xef\xbc\x89");
    check(river && river->en == "Ara River" &&
              river->aux_get("pref").value_or("") == "FUKUSHIMA",
          "jpeq same-name river kept distinct with pref aux");
  }

  Renderer r(&dcr);

  // --- Regression oracle: all 19 examples, exact string equality ---
  auto cases = regression_cases();
  check(cases.size() == 19, "19 regression cases present");
  for (const auto& c : cases) {
    std::vector<std::string> got = r.render(c.spec);
    bool ok = got == c.expected;
    check(ok, std::string("regression ") + c.id);
    if (!ok) {
      std::printf("  expected:\n");
      for (auto& l : c.expected) std::printf("    %s\n", l.c_str());
      std::printf("  got:\n");
      for (auto& l : got) std::printf("    %s\n", l.c_str());
    }
  }

  // --- Unknown / reserved / missing (ported from test_dcr_render.py) ---
  {
    Spec s; s.kind = "mt43_hypocenter"; s.rc = 3; s.dc = 2; s.it = 0;
    s.time = "2026/12/13 05:35"; s.epicenter = 9999; s.magnitude = 6.5;
    s.depth_km = 40; s.latitude = "50.0"; s.longitude = "142.0";
    auto lines = r.render(s);
    check(contains(lines, "Epicenter (code 9999)"), "unknown epicenter visible");
    check(!any_japanese(lines), "unknown epicenter: no Japanese");
  }
  {
    Spec s; s.kind = "mt43_volcano"; s.rc = 2; s.dc = 8; s.it = 0;
    s.time = "2026/12/13 05:35"; s.volcano = 9999; s.warning = 98;
    s.municipalities = {4321400}; s.has_municipalities = true;
    s.prefecture = 43;
    auto lines = r.render(s);
    check(contains(lines, "Volcano (code 9999)"), "unknown volcano visible");
    check(contains(lines, "Volcano warning code (code 98)"),
          "unknown volcano warning visible");
    s.warning = 3;  // reserved range 1-5
    lines = r.render(s);
    check(contains(lines, "Reserved (code 3)"), "reserved range code visible");
    s.volcano = 503; s.warning = 52; s.municipalities = {9999999};
    lines = r.render(s);
    check(contains(lines, "Unknown municipality name (code 9999999)"),
          "unknown municipality visible");
    check(r.municipality(43214) == "Aso City",
          "standard_area_code municipality resolves");
    check(!any_japanese(lines), "volcano unknowns: no Japanese");
  }
  {
    Spec s; s.kind = "mt44"; s.a1 = 1; s.country = 999; s.provider = 7;
    s.hazard = 999; s.severity = 9; s.instruction = 42;
    s.time = "2026/12/13 05:35";
    auto lines = r.render(s);
    check(contains(lines, "(code 999)"), "unknown hazard/country visible");
    check(contains(lines, "Provider (code 7)"), "unknown provider visible");
    check(contains(lines, "Instruction not available "
                          "(country/region library, code 42)"),
          "foreign instruction fixed form");
    check(!any_japanese(lines), "mt44 unknowns: no Japanese");
  }
  {
    Spec s; s.kind = "mt43_future"; s.dc = 15; s.rc = 9; s.it = 3;
    s.extra["some_code"] = "123";
    auto lines = r.render(s);
    check(contains(lines, "Disaster category (code 15)"),
          "unknown kind: dc visible");
    check(contains(lines, "some_code=123"), "unknown kind: fields preserved");
    check(!any_japanese(lines), "unknown kind: no Japanese");
  }
  {
    Spec s; s.kind = "mt43_marine"; s.rc = 3; s.dc = 14; s.it = 0;
    auto lines = r.render(s);
    check(contains(lines, "(time missing)"), "missing time visible");
    check(contains(lines, "(Marine warning code missing)"),
          "missing warning visible");
  }

  // --- Correction / cancellation / update / all-clear ---
  {
    Spec s; s.kind = "mt43_weather"; s.rc = 2; s.dc = 10; s.it = 1;
    s.time = "2026/12/13 05:35"; s.region = 430000; s.subcategory = 2;
    s.state = 1; s.old_level = 4; s.level = 5; s.since = "05:30";
    check(r.render(s)[0].rfind("[[WEATHER WARNING]] <CORRECTION> ", 0) == 0,
          "weather correction token");
    Spec m; m.kind = "mt43_marine"; m.rc = 3; m.dc = 14; m.it = 2;
    m.time = "2026/12/13 05:35"; m.warning = 22; m.region = 5100;
    check(r.render(m)[0].rfind("[[MARINE WARNING]] <CANCELLED> ", 0) == 0,
          "marine cancellation token");
    Spec e; e.kind = "mt43_eew"; e.rc = 1; e.dc = 1; e.it = 2;
    e.previous = "X | M:6.5";
    check(r.render(e) ==
              std::vector<std::string>{"[EEW] <CANCELLED> X | M:6.5"},
          "eew cancellation form");
    Spec t; t.kind = "mt43_tsunami"; t.rc = 2; t.dc = 5; t.it = 2;
    check(r.render(t) ==
              std::vector<std::string>{"[[TSUNAMI WR]] <ALL LIFTED>"},
          "tsunami all-lifted form");
    Spec l; l.kind = "mt44_l_alert"; l.country = 111; l.provider = 4;
    l.hazard = 68; l.severity = 2; l.instruction = 512; l.prefecture = 43;
    l.municipalities = {4321400}; l.has_municipalities = true;
    l.time = "2026/12/13 05:35"; l.a1 = 2;
    check(contains(r.render(l), "<UPDATE>"), "mt44 update token");
    l.a1 = 3;
    check(contains(r.render(l), "<ALL CLEAR>"), "mt44 all-clear token");
  }

  // --- Test marking on every line ---
  {
    Spec s; s.kind = "mt43_tsunami"; s.rc = 7; s.dc = 5; s.it = 0;
    s.time = "2026/12/13 05:35"; s.warning = 4; s.region = 101;
    s.height = 3; s.arrival = "06:05"; s.notice = 121;
    auto lines = r.render(s);
    bool all = true;
    for (auto& l : lines) all &= l.rfind("[[TEST]] ", 0) == 0;
    check(all && lines.size() == 3, "Rc=7 prefixes every line");
    Spec h; h.kind = "mt44"; h.a1 = 1; h.country = 111; h.provider = 4;
    h.hazard = 113; h.severity = 2; h.time = "2026/12/13 05:35";
    lines = r.render(h);
    all = true;
    for (auto& l : lines) all &= l.rfind("[[TEST]] ", 0) == 0;
    check(all, "test hazard 113 prefixes every line");
    Spec v; v.kind = "mt43_volcano"; v.rc = 2; v.dc = 8; v.it = 0;
    v.time = "2026/12/08 14:10"; v.volcano = 503; v.warning = 52;
    v.municipalities = {4321400}; v.has_municipalities = true;
    v.prefecture = 43;
    check(!contains(r.render(v), "[[TEST]]"), "real alert not test-marked");
  }

  // --- Fixed forms ---
  {
    Spec s; s.kind = "mt43_typhoon"; s.rc = 3; s.dc = 12; s.it = 0;
    s.time = "2026/12/13 05:35"; s.number = 12;
    s.name = "\xe5\x8f\xb0\xe9\xa2\xa8";  // Japanese free text
    s.reference_time = 1; s.scale = 1; s.intensity = 2;
    s.pressure_hpa = 950; s.wind_ms = 45; s.latitude = "25.0";
    s.longitude = "130.0"; s.movement = "NNE 20km/h";
    auto lines = r.render(s);
    check(any_japanese(lines), "typhoon: Japanese free text flows as-is");
    check(!contains(lines, "omitted"), "typhoon: nothing omitted");
  }
  {
    Spec s; s.kind = "mt43_tsunami"; s.rc = 1; s.dc = 5; s.it = 0;
    s.time = "2026/12/13 05:35"; s.warning = 4; s.region = 101; s.height = 3;
    s.arrival_special = "31:63";
    check(contains(r.render(s), "Arrival Already arrived"),
          "tsunami arrival special 31:63");
    s.arrival_special.reset(); s.arrival = "30:62";
    check(contains(r.render(s), "Arrival No data"),
          "tsunami arrival special in arrival field");
  }
  {
    Spec s; s.kind = "mt43_eew"; s.rc = 1; s.dc = 1; s.it = 0;
    s.time = "2026/12/13 05:35"; s.epicenter = 906; s.depth_code = 10;
    s.magnitude_code = 10; s.intensity_upper = 7;
    s.regions = {57}; s.has_regions = true;
    auto lines = r.render(s);
    check(contains(lines, "Assumptive hypocenter"), "assumptive hypocenter");
    check(!contains(lines, "M:1.0"), "assumptive not rendered as numbers");
  }
  {
    Spec s; s.kind = "mt43_volcano"; s.rc = 2; s.dc = 8; s.it = 0;
    s.time = "2026/12/08 14:10"; s.volcano = 503; s.warning = 52;
    s.municipalities = {4321400, 0, 0}; s.has_municipalities = true;
    s.prefecture = 43;
    auto lines = r.render(s);
    check(contains(lines, "Aso City, KUMAMOTO"), "padding slots skipped");
    check(!contains(lines, "(code 0)"), "padding not rendered as code 0");
  }
  {
    Spec s; s.kind = "mt43_marine"; s.rc = 3; s.dc = 14; s.it = 0; s.vn = 2;
    s.time = "2026/12/13 05:35"; s.warning = 22; s.region = 5100;
    check(r.render(s)[0].rfind("[[UNSUPPORTED VERSION]] Vn=2 ", 0) == 0,
          "unsupported version marking");
  }
  for (int vn : {0, 1}) {
    Spec s; s.kind = "mt43_marine"; s.rc = 3; s.dc = 14; s.it = 0; s.vn = vn;
    s.time = "2026/12/20 05:35"; s.warning = 22; s.region = 5100;
    check(!contains(r.render(s), "UNSUPPORTED VERSION"),
          "mt43 Vn 0/1 not marked unsupported");
  }
  for (int vn : {0, 1, 2}) {
    Spec s; s.kind = "mt44_l_alert"; s.country = 111; s.provider = 1;
    s.vn = vn; s.time = "2026/12/20 05:35";
    bool marked = contains(r.render(s), "UNSUPPORTED VERSION");
    check(marked == (vn > 1), "mt44 unsupported marking only for Vn>=2");
  }
  {
    Spec s; s.kind = "mt44_overseas"; s.a1 = 1; s.country = 71;
    s.provider = 5; s.hazard = 68; s.severity = 2; s.instruction = 10;
    s.library_version = 1; s.onset_code = 12000; s.b4_bits = 7;
    s.ex11 = true; s.time = "2026/12/13 05:35";
    auto lines = r.render(s);
    check(contains(lines, "Instruction not available "
                          "(country/region library, code 10)"),
          "mt44 overseas instruction form");
    check(contains(lines, "Instruction library version #2"),
          "mt44 library version line");
    check(contains(lines, "Expected onset time (reserved value, code 12000)"),
          "mt44 onset reserved form");
    check(contains(lines, "Hazard detail: none defined for this hazard type "
                          "(code 7)"),
          "mt44 hazard detail form");
    check(contains(lines, "(additional data omitted: undefined format)"),
          "mt44 EX11 omission form");
    check(!any_japanese(lines), "mt44 overseas: no Japanese");
  }

  // --- Japanese-leak guard ---
  {
    std::string leak = "[EEW] \xe9\x9c\x87\xe6\xba\x90|M:6.5";
    std::string guarded = guard_english_text(leak);
    check(guarded == leak,
          "guard passes Japanese unknown word as-is");
    check(guard_english_text("[EEW] M:6.5") == "[EEW] M:6.5",
          "guard leaves clean English untouched");
    std::string dc4 = "[NANKAI TROUGH] Headline (Japanese original, "
                      "page 1/1): \xe5\x8d\x97\xe6\xb5\xb7";
    check(guard_english_text(dc4) == dc4,
          "guard preserves Japanese-original fixed frame");
    check(guard_english_text(leak, true) == leak,
          "guard allow_japanese passes operator text");
    std::string halfwidth = "x\xef\xbd\xb6y";  // halfwidth katakana
    check(guard_english_text(halfwidth) == halfwidth,
          "guard passes halfwidth katakana as-is");
    std::string invalid = "a\xff\xfe b";
    check(guard_english_text(invalid) == "a(untranslated) b",
          "guard replaces invalid UTF-8 run");
  }

  // --- Transport chunking keeps [[TEST]] on every chunk ---
  {
    Spec s; s.kind = "mt43_tsunami"; s.rc = 7; s.dc = 5; s.it = 0;
    s.time = "2026/12/13 05:35"; s.warning = 4; s.region = 101;
    s.height = 3; s.arrival = "06:05"; s.notice = 121;
    auto lines = r.render(s);
    auto chunks = split_for_transport(lines, 60, true);
    bool all_test = true, all_fit = true;
    for (auto& ch : chunks) {
      all_test &= ch.rfind("[[TEST]]", 0) == 0;
      all_fit &= ch.size() <= 60;
    }
    check(all_test, "every transport chunk carries [[TEST]]");
    check(all_fit, "every transport chunk within byte budget");
    check(chunks.size() > lines.size(), "long test line actually split");
  }

  // --- split_message: Python measured examples (PARITY-DETAILS 3.2) ---
  {
    check(split_message(std::string(200, 'x')).size() == 1,
          "split: 200 bytes unsplit");
    auto c201 = split_message(std::string(201, 'x'));
    check(c201.size() == 2 && c201[0].size() == 196 &&
              c201[1].size() == 17 &&
              c201[0].substr(190) == " <1/2>" &&
              c201[1].substr(11) == " <2/2>",
          "split: 201 bytes -> 196+17 with <i/n>");
    auto two = split_message(std::string(100, 'a') + "\n" +
                             std::string(100, 'b'));
    check(two.size() == 2 && two[0].size() == 106 &&
              two[1].size() == 106,
          "split: two 100-byte lines numbered");
    std::string jp;
    for (int i = 0; i < 70; ++i) jp += "\xe3\x81\x82";  // あ x70
    auto cj = split_message(jp);
    check(cj.size() == 2 && cj[0].size() == 195 && cj[1].size() == 27,
          "split: 70 Japanese chars -> 195+27");
    auto pipe = split_message(std::string(150, 'a') + "|" +
                              std::string(100, 'b'));
    check(pipe.size() == 2 && pipe[0].back() == '>' &&
              pipe[0].find('|') == 150,
          "split: break after last | (typhoon/test/DM form)");
    // " | " field delimiter: Python split_message parity --
    // break after the last '|', chunk byte counts match JPEQ.
    auto delim = split_message(std::string(150, 'a') + " | " +
                               std::string(100, 'b'));
    check(delim.size() == 2 &&
              delim[0] == std::string(150, 'a') + " | <1/2>" &&
              delim[1] == std::string(100, 'b') + " <2/2>",
          "split: break after last | (Python parity)");
    // Delimiter near the 190-byte target: first chunk stays
    // within 200 incl. numbering, remainder is the next field.
    auto near = split_message(std::string(188, 'a') + " | " +
                              std::string(60, 'b'));
    check(near.size() == 2 && near[0].size() <= 200 &&
              near[1].size() <= 200 &&
              near[0].find('|') == 189 &&
              near[1].rfind(std::string(60, 'b'), 0) == 0,
          "split: ' | ' near budget, chunks within 200");
    auto mem = split_message("[[MEMORIAL]] X | " +
                                 std::string(300, 'y'),
                             200, true);
    bool mem_ok = mem.size() >= 2;
    for (auto& c : mem) mem_ok &= c.size() <= 200;
    check(mem_ok, "split memorial: chunks within cap, numbered");
    auto url_first = split_message("https://example.jp/" +
                                       std::string(300, 'z'),
                                   200, true);
    check(!url_first.empty(), "split memorial: leading long URL ends");
  }

  // --- Degraded mode: no dictionary at all ---
  {
    Renderer bare(nullptr);
    Spec s; s.kind = "mt43_eew"; s.rc = 1; s.dc = 1; s.it = 0;
    s.time = "2026/12/13 05:35"; s.epicenter = 906; s.magnitude = 6.5;
    s.depth_km = 40; s.intensity_upper = 7;
    s.regions = {57}; s.has_regions = true; s.notice = 201;
    auto lines = bare.render(s);
    check(contains(lines, "(code 906)"), "degraded: epicenter code visible");
    check(!any_japanese(lines), "degraded: no Japanese");
    check(lines.size() == 1, "degraded: EEW renders one line (no notice line)");
  }

  std::printf("%d passed, %d failed\n", g_pass, g_fail);
  return g_fail == 0 ? 0 : 1;
}

#pragma once
// MT43/MT44 English rendering: C++17 port of the Python reference
// (logic-completeness-2026-12-13/dcr_render.py).  Every English string
// comes from the pre-translated dictionary or a fixed template here;
// there is no runtime AI/machine translation.
//
// Preservation rules (identical to the Python reference):
//  * unknown/untranslated/reserved code -> visible "(code N)" form,
//    never dropped, never the Japanese name;
//  * missing field -> visible "(... missing)" placeholder;
//  * Japanese free text -> visible omission marker, except the Dc4
//    Nankai headline kept as the Japanese original inside its fixed
//    English frame;
//  * training/test (MT43 Rc=7, MT44 A1=0 and test-indicating codes)
//    prefixes EVERY line -- and, via split_for_transport(), every
//    transport chunk -- with [[TEST]];
//  * correction/cancellation/update/all-clear tokens in current
//    JPEQ syntax; padding code 0 in area lists is skipped.

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "jpeq_lite/dictionary.hpp"

namespace jpeq_lite {

// Structured input: one decoded MT43/MT44 message.  All fields are
// optional; absent fields render as visible placeholders, exactly as
// missing keys do in the Python reference.
struct Spec {
  std::optional<std::string> kind;  // e.g. "mt43_eew"; may be inferred
  std::optional<int64_t> rc, dc, it, vn;             // MT43 header
  std::optional<int64_t> a1, country, provider;      // MT44 header
  std::optional<int64_t> hazard, severity, instruction;
  std::optional<std::string> instruction_library;    // a/b/country/japan
  std::optional<int64_t> epicenter, depth_km, depth_code, magnitude_code;
  std::optional<double> magnitude;
  std::optional<int64_t> intensity_upper, intensity;
  std::optional<int64_t> info, page, pages;          // Dc4
  std::optional<int64_t> warning, region, height, notice, potential;
  std::optional<int64_t> volcano, type, phenomenon, hours;
  std::optional<int64_t> prefecture;
  std::optional<int64_t> subcategory, state, old_level, level, level_code;
  std::optional<int64_t> number, reference_time, scale, pressure_hpa, wind_ms;
  // Dc12 only (IS-QZSS-DCR-017 Table 4.1.2-47): Bt base time as JST
  // display string, Du elapsed hours from the analysis, W2 gust.
  // Absent in the Python-reference form, so the regression examples
  // render unchanged; present from a real satellite frame.
  std::optional<std::string> base_time;
  std::optional<int64_t> elapsed_hours, gust_ms;
  std::optional<int64_t> latitude_hemisphere, longitude_hemisphere;
  std::optional<int64_t> library_version, onset_code, a7;
  std::optional<int64_t> b4_bits, hazard_detail;
  bool assumptive_hypocenter = false;
  std::optional<bool> final;
  bool ex11 = false;
  bool test = false;
  std::optional<std::string> time, previous, headline_ja, headline;
  std::optional<std::string> name, movement, latitude, longitude;
  std::optional<std::string> arrival, arrival_special, since;
  std::vector<int64_t> regions, municipalities, prefectures;
  bool has_regions = false, has_municipalities = false, has_prefectures = false;
  // Any further fields of an unknown kind, preserved visibly (sorted).
  std::map<std::string, std::string> extra;
};

class Renderer {
 public:
  // dict may be nullptr (degraded mode: fixed English forms only,
  // every coded value renders as a visible "(code N)" marker).
  explicit Renderer(const Dictionary* dict) : dict_(dict) {}

  std::vector<std::string> render(const Spec& spec) const;

  // Dictionary helpers, exposed for tests and the network-side code.
  std::string en(std::string_view section, std::optional<int64_t> code,
                 std::optional<std::string_view> label = std::nullopt) const;
  std::string en_str(std::string_view section, std::optional<std::string> code,
                     std::optional<std::string_view> label = std::nullopt) const;
  std::string municipality(std::optional<int64_t> code) const;
  std::string phrase(std::string_view section, std::string_view key,
                     std::string_view fallback) const;
  static bool is_test(const Spec& spec);

 private:
  std::string field_label(std::string_view section) const;
  std::string unknown(std::string_view code, std::string_view section,
                      std::optional<std::string_view> label) const;
  std::string provider(std::optional<int64_t> country,
                       std::optional<int64_t> code) const;
  std::optional<std::string> instruction(const Spec& s) const;
  std::vector<std::string> mt44_extras(const Spec& s,
                                       std::string_view heading) const;

  const Dictionary* dict_;
};

// --- Final Japanese-leak guard -------------------------------------------
// Single O(n) pass, no dictionary access, never blocks or delays: a
// leaking run of Japanese is replaced in place by "(untranslated)"
// and the message is sent immediately (EEW included).  Text after the
// fixed "Japanese original" marker is the documented Dc4/J-ALERT
// fixed-frame exception and is preserved.  allow_japanese is only
// for the operator's own free-text custom send, mirroring v4.0.
bool contains_japanese(std::string_view text);
std::string guard_english_text(std::string_view text,
                               bool allow_japanese = false);

// Python split_message (jpeq_tx_yakitama_40.py lines 1330-1447):
// 200-byte cap, 10-byte tag reserve (190-byte chunk target), a text
// that fits whole is returned unsplit, and when the result has two
// or more chunks each gets a trailing " <i/n>" number (omitted on a
// chunk where the number would exceed the cap).  Normal mode packs
// physical lines and breaks long lines after the last '|' within
// the target; memorial mode breaks at " | " / '/' / ' ' and keeps
// URLs whole (the Python memorial mode's offset bug and its
// infinite loop on a leading over-long URL are NOT reproduced;
// see firmware/PARITY-DETAILS-v0.1.md section 3.3).
std::vector<std::string> split_message(const std::string& text,
                                       size_t max_bytes = 200,
                                       bool memorial = false);

// Split rendered lines into transport chunks of at most max_bytes,
// one Python split_message per line.  When is_test, every chunk
// carries the [[TEST]] prefix (the first chunk of a line already
// has it from render(); continuation chunks get it added, within
// the byte budget).
std::vector<std::string> split_for_transport(
    const std::vector<std::string>& lines, size_t max_bytes, bool is_test);

}  // namespace jpeq_lite

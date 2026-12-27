#include "jpeq_lite/render.hpp"

#include <cstdio>
#include <cmath>  // llround

namespace jpeq_lite {
namespace {

// UTF-8 decode one code point; returns bytes consumed (0 = invalid).
size_t decode_utf8(std::string_view s, uint32_t* cp) {
  if (s.empty()) return 0;
  uint8_t c = static_cast<uint8_t>(s[0]);
  if (c < 0x80) { *cp = c; return 1; }
  int n = (c >= 0xF0) ? 4 : (c >= 0xE0) ? 3 : (c >= 0xC0) ? 2 : 0;
  if (n == 0 || s.size() < static_cast<size_t>(n)) return 0;
  uint32_t v = c & (0x7Fu >> n);
  for (int i = 1; i < n; ++i) {
    uint8_t cc = static_cast<uint8_t>(s[i]);
    if ((cc & 0xC0) != 0x80) return 0;
    v = (v << 6) | (cc & 0x3F);
  }
  *cp = v;
  return static_cast<size_t>(n);
}

bool is_japanese_cp(uint32_t cp) {
  return (cp >= 0x3040 && cp <= 0x30FF) ||  // hiragana + katakana
         (cp >= 0x31F0 && cp <= 0x31FF) ||  // katakana extensions
         (cp >= 0x3400 && cp <= 0x4DBF) ||  // CJK ext A
         (cp >= 0x4E00 && cp <= 0x9FFF) ||  // CJK unified
         (cp >= 0xFF66 && cp <= 0xFF9F);    // halfwidth katakana
}

std::string upper_ascii(std::string_view s) {
  std::string out(s);
  for (char& c : out)
    if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
  return out;
}

std::string replace_all(std::string s, std::string_view from,
                        std::string_view to) {
  size_t pos = 0;
  while ((pos = s.find(from, pos)) != std::string::npos) {
    s.replace(pos, from.size(), to);
    pos += to.size();
  }
  return s;
}

std::string num(int64_t v) { return std::to_string(v); }

// Missing -> "(key missing)"; Japanese free text flows as-is
// (2026-12-20, YNGMT: unknown words go out in Japanese rather
// than being omitted or machine-translated with delay).
std::string val(const std::optional<std::string>& v, const char* key) {
  if (!v) return std::string("(") + key + " missing)";
  return *v;
}
std::string val_num(const std::optional<int64_t>& v, const char* key) {
  if (!v) return std::string("(") + key + " missing)";
  return num(*v);
}

// Integer fixed-point formatting (0.2.21): float printf pulls
// _dtoa_r, which mallocs; on the device that malloc is where a
// corrupted heap first aborts (router coredump, 2026-12-27).
// Same strings for the values rendered here, no allocation.
std::string fmt_fixed(double v, int decimals) {
  long long scale = 1;
  for (int i = 0; i < decimals; ++i) scale *= 10;
  long long t = llround(v * static_cast<double>(scale));
  long long a = t < 0 ? -t : t;
  std::string frac = std::to_string(a % scale);
  frac = std::string(static_cast<size_t>(decimals) - frac.size(),
                     '0') +
         frac;
  return std::string(t < 0 ? "-" : "") + std::to_string(a / scale) +
         "." + frac;
}

std::string magnitude_text(const Spec& s) {
  if (!s.magnitude) return "(magnitude missing)";
  return fmt_fixed(*s.magnitude, 1);
}
std::string depth_text(const Spec& s) {
  if (!s.depth_km) return "(depth missing)";
  return num(*s.depth_km) + "km";
}

}  // namespace

bool contains_japanese(std::string_view text) {
  size_t i = 0;
  while (i < text.size()) {
    uint32_t cp = 0;
    size_t n = decode_utf8(text.substr(i), &cp);
    if (n == 0) { ++i; continue; }  // invalid byte: guard handles it
    if (is_japanese_cp(cp)) return true;
    i += n;
  }
  return false;
}

std::string guard_english_text(std::string_view text, bool allow_japanese) {
  if (allow_japanese) return std::string(text);
  // Documented fixed-frame exception: everything from the
  // "Japanese original" marker onward is intentional preservation.
  size_t marker = text.find("Japanese original");
  std::string_view head =
      (marker == std::string_view::npos) ? text : text.substr(0, marker);
  std::string_view tail =
      (marker == std::string_view::npos) ? std::string_view()
                                         : text.substr(marker);
  std::string out;
  out.reserve(text.size());
  size_t i = 0;
  bool in_run = false;
  while (i < head.size()) {
    uint32_t cp = 0;
    size_t n = decode_utf8(head.substr(i), &cp);
    bool bad = (n == 0);  // Japanese flows as-is; invalid bytes marked
    if (bad) {
      if (!in_run) out += "(untranslated)";
      in_run = true;
      i += (n == 0 ? 1 : n);
    } else {
      in_run = false;
      out.append(head.substr(i, n));
      i += n;
    }
  }
  out.append(tail);
  return out;
}

namespace {

// Largest byte count <= limit that does not split a UTF-8 sequence;
// at least one character when the string is non-empty (Python
// advances one character when nothing fits).
size_t utf8_fit(const std::string& s, size_t limit) {
  if (s.size() <= limit) return s.size();
  size_t cut = limit;
  while (cut > 0 && cut < s.size() &&
         (static_cast<uint8_t>(s[cut]) & 0xC0) == 0x80)
    --cut;
  if (cut == 0) {
    uint32_t cp = 0;
    size_t n = decode_utf8(std::string_view(s), &cp);
    cut = n ? n : 1;
  }
  return cut;
}

std::string strip_ws(const std::string& s) {
  size_t b = s.find_first_not_of(" \t\r\n");
  if (b == std::string::npos) return "";
  size_t e = s.find_last_not_of(" \t\r\n");
  return s.substr(b, e - b + 1);
}

std::vector<std::string> split_normal(const std::string& text,
                                      size_t target) {
  std::vector<std::string> chunks;
  std::string current;
  auto flush = [&]() {
    if (!current.empty()) {
      chunks.push_back(current);
      current.clear();
    }
  };
  size_t pos = 0;
  while (true) {
    size_t nl = text.find('\n', pos);
    std::string line = text.substr(
        pos, nl == std::string::npos ? std::string::npos : nl - pos);
    if (line.size() <= target) {
      size_t need = current.empty() ? line.size() : current.size() + 1 + line.size();
      if (need <= target) {
        if (!current.empty()) current += "\n";
        current += line;
      } else {
        flush();
        current = line;
      }
    } else {
      flush();
      std::string rest = line;
      while (rest.size() > target) {
        size_t cut = utf8_fit(rest, target);
        // Python split_message parity (2026-12-14 byte-count
        // order): break after the last '|' inside the budget,
        // exactly as Python, so chunk byte counts match JPEQ
        // for the same input text.  The " | " delimiter and
        // source tag remain the only intentional byte increases.
        size_t pipe = rest.rfind('|', cut - 1);
        if (pipe != std::string::npos && pipe + 1 <= cut) cut = pipe + 1;
        std::string piece = strip_ws(rest.substr(0, cut));
        if (!piece.empty()) chunks.push_back(piece);
        rest = strip_ws(rest.substr(cut));
      }
      current = rest;  // may pack with following lines (Python)
    }
    if (nl == std::string::npos) break;
    pos = nl + 1;
  }
  flush();
  if (chunks.empty()) chunks.push_back(text);
  return chunks;
}

std::vector<std::string> split_memorial(const std::string& text,
                                        size_t target) {
  std::vector<std::string> chunks;
  std::string rest = text;
  while (rest.size() > target) {
    size_t cut = utf8_fit(rest, target);
    // Keep a URL whole: if the cut falls inside an https:// token,
    // move the cut to the token start (unless the token starts the
    // remainder, where Python loops forever; there we hard-cut).
    size_t url = rest.rfind("https://", cut);
    if (url != std::string::npos && url > 0) {
      size_t url_end = rest.find_first_of(" \t\r\n", url);
      if (url_end == std::string::npos) url_end = rest.size();
      if (url < cut && cut < url_end) cut = url;
    }
    // Separator preference: " | ", then '/', then ' ' (Python).
    size_t sep = std::string::npos;
    size_t sep_len = 1;
    size_t p = rest.rfind(" | ", cut);
    if (p != std::string::npos && p > 0 && p < cut) {
      sep = p;
      sep_len = 3;
    } else if ((p = rest.rfind('/', cut - 1)) != std::string::npos &&
               p > 0) {
      sep = p;
    } else if ((p = rest.rfind(' ', cut - 1)) != std::string::npos &&
               p > 0) {
      sep = p;
    }
    std::string piece;
    if (sep != std::string::npos) {
      piece = strip_ws(rest.substr(0, sep));
      rest = strip_ws(rest.substr(sep + sep_len));
    } else {
      piece = strip_ws(rest.substr(0, cut));
      rest = strip_ws(rest.substr(cut));
    }
    if (piece.empty()) {  // progress guard; never loop
      piece = rest.substr(0, utf8_fit(rest, target));
      rest = strip_ws(rest.substr(piece.size()));
    }
    chunks.push_back(piece);
  }
  if (!rest.empty()) chunks.push_back(rest);
  // Merge a short tail into the previous chunk (Python lines
  // 1372-1384): <50 bytes, no URL / " | " / '/' / ' ', fits target.
  if (chunks.size() >= 2) {
    const std::string& tail = chunks.back();
    if (tail.size() < 50 &&
        tail.find("https://") == std::string::npos &&
        tail.find(" | ") == std::string::npos &&
        tail.find('/') == std::string::npos &&
        tail.find(' ') == std::string::npos &&
        chunks[chunks.size() - 2].size() + 1 + tail.size() <= target) {
      chunks[chunks.size() - 2] += " " + tail;
      chunks.pop_back();
    }
  }
  if (chunks.empty()) chunks.push_back(text);
  return chunks;
}

}  // namespace

std::vector<std::string> split_message(const std::string& text,
                                       size_t max_bytes, bool memorial) {
  if (max_bytes < 16) max_bytes = 16;
  if (text.size() <= max_bytes) return {text};
  size_t target = max_bytes > 10 ? max_bytes - 10 : max_bytes;
  auto chunks = memorial ? split_memorial(text, target)
                         : split_normal(text, target);
  if (chunks.size() < 2) return chunks;
  for (size_t i = 0; i < chunks.size(); ++i) {
    std::string tag = " <" + std::to_string(i + 1) + "/" +
                      std::to_string(chunks.size()) + ">";
    if (chunks[i].size() + tag.size() <= max_bytes) chunks[i] += tag;
  }
  return chunks;
}

std::vector<std::string> split_for_transport(
    const std::vector<std::string>& lines, size_t max_bytes, bool is_test) {
  static const std::string kTestPrefix = "[[TEST]] ";
  std::vector<std::string> chunks;
  for (const std::string& line : lines) {
    size_t budget = is_test && max_bytes > kTestPrefix.size()
                        ? max_bytes - kTestPrefix.size()
                        : max_bytes;
    auto parts = split_message(line, budget, false);
    for (size_t i = 0; i < parts.size(); ++i) {
      if (is_test && i > 0 &&
          parts[i].rfind(kTestPrefix, 0) != 0)
        chunks.push_back(kTestPrefix + parts[i]);
      else
        chunks.push_back(parts[i]);
    }
  }
  return chunks;
}

// ---------------------------------------------------------------------
// Dictionary helpers (mirror dcr_render.py)
// ---------------------------------------------------------------------

std::string Renderer::field_label(std::string_view section) const {
  if (dict_) {
    if (auto e = dict_->find("mt43_field_label", section)) {
      if (!e->en_null && !e->en.empty())
        return std::string(e->en);
    }
  }
  return std::string();
}

std::string Renderer::unknown(std::string_view code, std::string_view section,
                              std::optional<std::string_view> label) const {
  std::string lab = label ? std::string(*label) : field_label(section);
  if (!lab.empty()) return lab + " (code " + std::string(code) + ")";
  return "(code " + std::string(code) + ")";
}

std::string Renderer::en_str(std::string_view section,
                             std::optional<std::string> code,
                             std::optional<std::string_view> label) const {
  if (!code) {
    std::string lab = label ? std::string(*label) : field_label(section);
    if (lab.empty()) lab = std::string(section);
    return "(" + lab + " missing)";
  }
  std::optional<EntryView> entry;
  if (dict_) entry = dict_->find(section, *code);
  if (!entry) return unknown(*code, section, label);
  if (entry->en_null || entry->en.empty())
    return unknown(*code, section, label);
  std::string text(entry->en);
  if (entry->status == kStatusReserved || text == "Reserved") {
    if (text == "Reserved") return "Reserved (code " + *code + ")";
    return text + " (code " + *code + ")";
  }
  return text;
}

std::string Renderer::en(std::string_view section,
                         std::optional<int64_t> code,
                         std::optional<std::string_view> label) const {
  if (!code) return en_str(section, std::nullopt, label);
  return en_str(section, num(*code), label);
}

std::string Renderer::phrase(std::string_view section, std::string_view key,
                             std::string_view fallback) const {
  if (dict_) {
    if (auto e = dict_->find(section, key)) {
      if (!e->en_null && !e->en.empty())
        return std::string(e->en);
    }
  }
  return std::string(fallback);
}

std::string Renderer::municipality(std::optional<int64_t> code) const {
  if (!code) return "(Municipality missing)";
  if (dict_) {
    if (auto e = dict_->find("municipality", *code)) {
      if (!e->en_null && !e->en.empty())
        return std::string(e->en);
    }
    if (auto e = dict_->municipality_by_standard_code(*code)) {
      if (!e->en_null && !e->en.empty())
        return std::string(e->en);
    }
  }
  return "Unknown municipality name (code " + num(*code) + ")";
}

std::string Renderer::provider(std::optional<int64_t> country,
                               std::optional<int64_t> code) const {
  if (!code) return "(Provider missing)";
  if (dict_ && country) {
    std::string key = "dcx_provider/" + num(*country) + "/" + num(*code);
    if (auto e = dict_->find_key(key)) {
      if (!e->en_null && !e->en.empty()) {
        std::string text(e->en);
        if (text == "Reserved") return "Reserved (code " + num(*code) + ")";
        return text;
      }
    }
  }
  std::string frame = phrase("dcx_phrase", "provider_unknown",
                             "Source: {country} / Provider (code {a3})");
  frame = replace_all(frame, "{country}", en("dcx_country", country,
                                             std::string_view("Country/region")));
  frame = replace_all(frame, "{a3}", num(*code));
  return frame;
}

namespace {

std::string codes_join(const Renderer& r, const std::vector<int64_t>& values,
                       bool present, const char* key, const char* section,
                       bool municipality) {
  std::string out;
  bool any = false;
  if (present) {
    for (int64_t c : values) {
      if (c == 0) continue;  // padding slot: no object
      if (any) out += ", ";
      out += municipality ? r.municipality(c) : r.en(section, c);
      any = true;
    }
  }
  if (!any) return std::string("(") + key + " missing)";
  return out;
}

std::string area_suffix(const Renderer& r, const Spec& s) {
  if (!s.prefecture) return std::string();
  return ", " + r.en("prefecture", s.prefecture);
}

}  // namespace

std::optional<std::string> Renderer::instruction(const Spec& s) const {
  if (!s.instruction) return std::nullopt;
  const std::string& lib = s.instruction_library.value_or("");
  if (lib == "a" || lib == "international_a")
    return en("dcx_instruction_a", s.instruction,
              std::string_view("Instruction"));
  if (lib == "b" || lib == "international_b")
    return en("dcx_instruction_b", s.instruction,
              std::string_view("Instruction"));
  if (lib == "country" || lib == "country_region") {
    std::string frame = phrase(
        "dcx_phrase", "instruction_unavailable_country_library",
        "Instruction not available (country/region library, code {a11})");
    return replace_all(frame, "{a11}", num(*s.instruction));
  }
  if ((s.country && *s.country == 111) || lib == "japan")
    return en("dcx_instruction_japan", s.instruction,
              std::string_view("Instruction"));
  std::string frame = phrase(
      "dcx_phrase", "instruction_unavailable_country_library",
      "Instruction not available (country/region library, code {a11})");
  return replace_all(frame, "{a11}", num(*s.instruction));
}

std::vector<std::string> Renderer::mt44_extras(
    const Spec& s, std::string_view heading) const {
  std::vector<std::string> lines;
  std::string h(heading);
  if (s.a9) {
    lines.push_back(h + " Instruction library type: " +
                    en("dcx_library_type", s.a9,
                       std::string_view("Library type")));
  }
  if (s.library_version) {
    // A10 code 0 = edition #1 (dcx_library_version): display edition.
    std::string frame = phrase("dcx_phrase", "library_version_frame",
                               "Instruction library version {version}");
    std::string ver = en("dcx_library_version", s.library_version,
                         std::string_view("Library version"));
    if (ver.rfind("(code", 0) == 0 || ver.find("missing") != std::string::npos)
      ver = "#" + num(*s.library_version + 1);
    lines.push_back(h + " " + replace_all(frame, "{version}", ver));
  }
  std::optional<int64_t> onset = s.onset_code ? s.onset_code : s.a7;
  if (onset) {
    if (*onset >= 10081) {
      std::string frame = phrase(
          "dcx_phrase", "onset_time_reserved",
          "Expected onset time (reserved value, code {code})");
      lines.push_back(h + " " + replace_all(frame, "{code}", num(*onset)));
    } else if (*onset == 0) {
      lines.push_back(h + " Expected onset time (code 0)");
    } else {
      std::string week = s.a6 ? (" (" + en("dcx_onset_week", s.a6,
          std::string_view("Onset week")) + " week)") : "";
      lines.push_back(h + " Expected onset: " + num(*onset) +
                      " min into week" + week);
    }
  }
  if (s.a8) {
    lines.push_back(h + " Hazard duration: " +
                    en("dcx_duration", s.a8, std::string_view("Duration")));
  }
  if ((s.a12 && *s.a12) || (s.a13 && *s.a13) || (s.a14 && *s.a14) || (s.a15 && *s.a15) || (s.a16 && *s.a16)) {
    char buf[256];
    double lat = s.a12 ? (*s.a12 * 180.0 / 65535.0 - 90.0) : 0;
    double lon = s.a13 ? (*s.a13 * 360.0 / 131071.0 - 180.0) : 0;
    std::snprintf(buf, sizeof(buf),
        "Target ellipse: centre %s, %s | semi-major %s | semi-minor %s | azimuth %s deg",
        fmt_fixed(lat, 5).c_str(), fmt_fixed(lon, 5).c_str(),
        en("dcx_ellipse_axis_radius", s.a14, std::string_view("Radius")).c_str(),
        en("dcx_ellipse_axis_radius", s.a15, std::string_view("Radius")).c_str(),
        fmt_fixed(-90.0 + 180.0 * (s.a16 ? *s.a16 : 0) / 64.0, 2)
            .c_str());
    lines.push_back(h + " " + buf);
  }
  if (s.a18 && *s.a18) {
    lines.push_back(h + " Specific settings: " +
        en("dcx_specific_settings_type", s.a17,
           std::string_view("Specific settings")) +
        " (code " + num(s.a18 ? *s.a18 : 0) + ")");
  }
  if ((s.ex3 && *s.ex3) || (s.ex4 && *s.ex4) || (s.ex5 && *s.ex5) || (s.ex6 && *s.ex6) || (s.ex7 && *s.ex7)) {
    char buf[320];
    std::snprintf(buf, sizeof(buf),
        "Additional area: %s | ellipse centre %s, %s | semi-major %s | semi-minor %s | azimuth %s deg",
        en("dcx_evacuate_direction", s.ex2,
           std::string_view("Evacuate direction")).c_str(),
fmt_fixed(-90.0 + 180.0 * (s.ex3 ? *s.ex3 : 0) / 131071.0, 5).c_str(),
        fmt_fixed(45.0 + 180.0 * (s.ex4 ? *s.ex4 : 0) / 131071.0, 5).c_str(),
        en("dcx_ellipse_axis_radius", s.ex5, std::string_view("Radius")).c_str(),
        en("dcx_ellipse_axis_radius", s.ex6, std::string_view("Radius")).c_str(),
        fmt_fixed(-90.0 + 180.0 * (s.ex7 ? *s.ex7 : 0) / 128.0, 2).c_str());
    lines.push_back(h + " " + buf);
  }
  if (s.hazard_detail || s.b4_bits) {
    int64_t bits = s.b4_bits ? *s.b4_bits : *s.hazard_detail;
    std::string text = phrase("dcx_phrase", "hazard_detail_unsupported",
                              "Hazard detail: none defined for this hazard type");
    if (bits != 0) text += " (code " + num(bits) + ")";
    lines.push_back(h + " " + text);
  }
  if (s.ex11) {
    lines.push_back(h + " " + phrase("dcx_phrase", "ex11_omitted",
                                     "(additional data omitted: undefined format)"));
  }
  return lines;
}

bool Renderer::is_test(const Spec& s) {
  if (s.test) return true;
  if (s.rc && *s.rc == 7) return true;        // MT43 training/test
  if (s.a1 && *s.a1 == 0) return true;        // MT44 test
  if (s.hazard && (*s.hazard == 13 || *s.hazard == 113)) return true;
  bool japan = !s.country || *s.country == 111;
  if (japan && s.instruction &&
      (*s.instruction == 126 || *s.instruction == 136))
    return true;
  return false;
}

// ---------------------------------------------------------------------
// Per-category renderers
// ---------------------------------------------------------------------

namespace {

struct Ctx {
  const Renderer& r;
  const Dictionary* dict;
  const Spec& s;

  std::string arrival(const char* special_section) const {
    if (s.arrival_special)
      return r.en_str(special_section, s.arrival_special,
                      std::string_view("Arrival time"));
    if (!s.arrival) return "(arrival missing)";
    if (dict && dict->find(special_section, *s.arrival))
      return r.en_str(special_section, s.arrival,
                      std::string_view("Arrival time"));
    return val(s.arrival, "arrival");
  }
  std::string lat_hemi() const {
    return r.en("latitude_hemisphere", s.latitude_hemisphere.value_or(0));
  }
  std::string lon_hemi() const {
    return r.en("longitude_hemisphere", s.longitude_hemisphere.value_or(0));
  }
  bool is_final() const {
    return s.final.value_or(s.rc && *s.rc == 3);
  }
};

std::vector<std::string> mt43_eew(const Ctx& c) {
  const Spec& s = c.s;
  if (s.it && *s.it == 2) {
    if (!s.previous) return {"[EEW] <CANCELLED> (previous message missing)"};
    return {"[EEW] <CANCELLED> " + val(s.previous, "previous")};
  }
  std::string region_text;
  bool any = false;
  if (s.has_regions) {
    for (int64_t code : s.regions) {
      if (code == 0) continue;
      if (any) region_text += " | ";
      region_text += c.r.en("eew_region", code);
      any = true;
    }
  }
  if (!any) region_text = "(regions missing)";
  std::string intensity = c.r.en("seismic_intensity_upper", s.intensity_upper);
  const std::string kPrefix = "Intensity ";
  if (intensity.rfind(kPrefix, 0) == 0) intensity.erase(0, kPrefix.size());
  std::string body;
  bool assumptive = s.assumptive_hypocenter ||
                    (s.depth_code && *s.depth_code == 10 && s.magnitude_code &&
                     *s.magnitude_code == 10);
  if (assumptive) {
    std::string detail = c.r.phrase(
        "mt43_phrase", "assumptive_hypocenter",
        "Assumptive hypocenter (fixed values; depth and magnitude "
        "not determined)");
    // Separator unified with network EEW (2026-12-19): " | ".
    body = "[EEW] " + val(s.time, "time") + " | " +
           c.r.en("epicenter", s.epicenter) + " | " + detail + " | I:" +
           intensity + " | " + region_text;
  } else {
    body = "[EEW] " + val(s.time, "time") + " | " +
           c.r.en("epicenter", s.epicenter) + " | M:" + magnitude_text(s) +
           " | I:" + intensity + " | D:" + depth_text(s) + " | " +
           region_text;
  }
  // No second fixed line (2026-12-17, YNGMT: the Beware of
  // strong shaking notice line is unnecessary).
  return {body};
}

std::vector<std::string> mt43_hypocenter(const Ctx& c) {
  const Spec& s = c.s;
  std::string epi = c.r.en("epicenter", s.epicenter);
  std::string fin = c.is_final() ? " [FINAL]" : "";
  return {
      "[[EARTHQUAKE]] " + val(s.time, "time") + " " + epi + fin,
      "[EQ] " + epi + "|M:" + magnitude_text(s) + "|D:" +
          depth_text(s) + "|(" + val(s.latitude, "latitude") +
          c.lat_hemi() + ", " +
          val(s.longitude, "longitude") + c.lon_hemi() + ")",
  };
}

std::vector<std::string> mt43_intensity(const Ctx& c) {
  const Spec& s = c.s;
  std::string pref = c.r.en("prefecture", s.prefecture);
  std::string fin = c.is_final() ? " [FINAL]" : "";
  return {
      "[[EARTHQUAKE]] " + val(s.time, "time") + " " + pref + fin,
      "[EQ] Max:" + pref + " I:" + c.r.en("seismic_intensity", s.intensity),
  };
}

std::vector<std::string> mt43_nankai(const Ctx& c) {
  const Spec& s = c.s;
  std::string tag;
  if (c.dict && s.info) {
    if (auto e = c.dict->find("nankai_info", *s.info)) {
      if (auto t = e->aux_get("jpeq_tag")) tag = std::string(*t);
    }
  }
  std::string header = (tag == "<ALERT>" || tag == "<WARNING>")
                           ? "[[MEGAQUAKE WR]]"
                           : "[[MEGAQUAKE INFO]]";
  std::string info_text = c.r.en("nankai_info", s.info);
  std::vector<std::string> lines;
  lines.push_back(header + " " + val(s.time, "time"));
  // Python JPEQ fixed sentences by tag; satellite A/B/C
  // distinction kept as a short suffix.
  std::string sentence;
  if (tag == "<SURVEYING>") {
    sentence = "Surveying for possible great earthquake along the "
               "Nankai Trough.";
    if (s.info && *s.info >= 1 && *s.info <= 3)
      sentence += " (Under investigation " +
                  std::string(1, char('A' + *s.info - 1)) + ")";
  } else if (tag == "<ALERT>")
    sentence = "High probability of a great earthquake.";
  else if (tag == "<WARNING>")
    sentence = "Increased probability of a great earthquake.";
  else if (tag == "<LIFTED>")
    sentence = "Survey completed. No significant anomaly detected.";
  else
    sentence = info_text;
  lines.push_back(tag.empty() ? "[NANKAI TROUGH] " + sentence
                              : "[NANKAI TROUGH] " + tag + " " + sentence);
  lines.push_back("[NANKAI TROUGH] https://www.jma.go.jp/bosai/nteq/");
  std::optional<std::string> headline =
      s.headline_ja ? s.headline_ja : s.headline;
  if (!headline) {
    lines.push_back("[NANKAI TROUGH] (headline missing)");
  } else {
    // Documented fixed-form exception: Japanese original inside the
    // English frame; never machine-translated.
    std::string frame = c.r.phrase(
        "mt43_phrase", "nankai_headline_frame",
        "Headline (Japanese original, page {Pn}/{Pm}): {Te}");
    frame = replace_all(frame, "{Pn}",
                        s.page ? num(*s.page) : std::string("?"));
    frame = replace_all(frame, "{Pm}",
                        s.pages ? num(*s.pages) : std::string("?"));
    frame = replace_all(frame, "{Te}", *headline);
    lines.push_back("[NANKAI TROUGH] " + frame);
  }
  return lines;
}

std::vector<std::string> mt43_tsunami(const Ctx& c) {
  const Spec& s = c.s;
  if (s.it && *s.it == 2) return {"[[TSUNAMI WR]] <ALL LIFTED>"};
  std::string warning = upper_ascii(c.r.en("tsunami_warning_code", s.warning));
  std::vector<std::string> lines{
      "[[TSUNAMI WR]] " + val(s.time, "time"),
      "[" + warning + "] " + c.r.en("tsunami_region", s.region) +
          "|Height " + c.r.en("tsunami_height", s.height) +
          "|Arrival " +
          c.arrival("tsunami_arrival_special"),
  };
  if (s.notice)
    lines.push_back("[TSUNAMI WR] " + c.r.en("notice", s.notice));
  return lines;
}

std::vector<std::string> mt43_nw_pacific(const Ctx& c) {
  const Spec& s = c.s;
  std::string header = "[[NW PACIFIC TSUNAMI]]";
  if (c.dict) {
    if (auto e = c.dict->find("dc", int64_t(6))) {
      if (auto h = e->aux_get("header")) header = std::string(*h);
    }
  }
  return {
      header + " " + val(s.time, "time"),
      "[NW PACIFIC TSUNAMI] " +
          c.r.en("nw_pacific_potential", s.potential) + " | " +
          c.r.en("coastal_region", s.region) + " | Height " +
          c.r.en("nw_pacific_height", s.height) + " | " +
          c.arrival("nw_pacific_arrival_special"),
  };
}

std::vector<std::string> mt43_volcano(const Ctx& c) {
  const Spec& s = c.s;
  // JPEQ form (Python _send_volcano_messages): title
  // [[VOLCANO WR]] date|name|Level n, body
  // [VOLCANO] <Lv.n LABEL> name (warning since HH:MM);
  // no L:n inside: the <Lv.n> tag already carries the level
  // (2026-12-17, YNGMT: first/no-change lines drop redundant L:n).
  // Municipalities are satellite-only, kept after the body.
  std::string correction = (s.it && *s.it == 1) ? " <CORRECTION>" : "";
  std::string name = c.r.en("volcano", s.volcano);
  std::string warning = c.r.en("volcano_warning_code", s.warning);
  std::string areas = codes_join(c.r, s.municipalities,
                                 s.has_municipalities, "municipalities",
                                 "municipality", true) +
                      area_suffix(c.r, s);
  std::string since = (s.time && s.time->size() >= 16)
                          ? s.time->substr(11, 5)
                          : val(s.time, "time");
  int level = 0;
  if (s.warning) {
    int w = static_cast<int>(*s.warning);
    if (w >= 11 && w <= 15) level = w - 10;
    else if (w >= 21 && w <= 25) level = w - 20;
  }
  std::string title = "[[VOLCANO WR]]" + correction + " " +
                      val(s.time, "time") + "|" + name;
  std::string body;
  if (level > 0) {
    static const char* kLabel[] = {"", "NORMAL", "DO NOT APPROACH CRATER",
                                   "DO NOT APPROACH VOLCANO",
                                   "PREPARE TO EVACUATE", "EVACUATE"};
    title += "|Level " + num(level);
    body = "[VOLCANO] <Lv." + num(level) + " " + kLabel[level] + "> " +
           name + " (" + warning + " since " + since + ")";
  } else {
    title += "|" + warning;
    body = "[VOLCANO] " + name + " (" + warning + " since " + since + ")";
  }
  if (!areas.empty()) body += " | " + areas;
  return {title, body};
}

std::vector<std::string> mt43_ashfall(const Ctx& c) {
  const Spec& s = c.s;
  // No Python JPEQ counterpart; JPEQ style title + prefixed body.
  std::string name = c.r.en("volcano", s.volcano);
  return {
      "[[ASH FALL]] " + val(s.time, "time") + "|" + name,
      "[ASH FALL] " + c.r.en("ashfall_type", s.type) + " | " +
          c.r.en("ashfall_code", s.phenomenon) + " expected within " +
          c.r.en("ashfall_expected_time", s.hours) + " | " +
          codes_join(c.r, s.municipalities, s.has_municipalities,
                     "municipalities", "municipality", true) +
          area_suffix(c.r, s),
  };
}

std::vector<std::string> mt43_weather(const Ctx& c) {
  const Spec& s = c.s;
  // Lifted (Ar=2, 2026-12-17): <LIFTED> form matching the
  // network weather lifted syntax; the pipeline may rewrite
  // the L: transition with the remembered previous level.
  bool lifted = s.state && *s.state == 2;
  std::string token;
  if (lifted) token = "<LIFTED>";
  else if (s.level && *s.level == 5) token = "<Lv.5 EMERGENCY>";
  else if (s.level) token = "<Lv." + num(*s.level) + ">";
  else token = "";  // other/unknown Ww: name carries it, visibly
  std::string transition;
  if (lifted)
    transition = "L:" + (s.old_level ? num(*s.old_level)
                        : s.level    ? num(*s.level)
                                     : std::string("?")) +
                 "->1";
  else if (s.level && s.old_level && *s.old_level != *s.level)
    // Only a real change carries L:old->new; first report and
    // no-change drop it (<Lv.n> already says the level).
    transition = "L:" + num(*s.old_level) + "->" + num(*s.level);
  std::string body = "[WX] ";
  if (!token.empty()) body += token + " ";
  body += c.r.en("weather_region", s.region) + " (";
  if (!transition.empty()) body += transition + " ";
  body += c.r.en("weather_subcategory", s.subcategory);
  if (!lifted && s.state && *s.state != 1)
    body += " " + c.r.en("weather_state", s.state);
  if (!lifted) body += " since " + val(s.since, "since");
  body += ")";
  return {"[[WEATHER WARNING]] " + val(s.time, "time"), body};
}

std::vector<std::string> mt43_flood(const Ctx& c) {
  const Spec& s = c.s;
  std::string jpeq_level;
  if (c.dict && s.level_code) {
    if (auto e = c.dict->find("flood_level", *s.level_code)) {
      if (auto t = e->aux_get("jpeq_level")) jpeq_level = std::string(*t);
    }
  }
  std::string level = s.level ? num(*s.level) : "(level missing)";
  std::string token = jpeq_level.empty()
                          ? "<Lv." + level + ">"
                          : "<Lv." + level + " " + jpeq_level + ">";
  return {
      "[[RIVER FLOOD]] " + val(s.time, "time"),
      "[WX] " + token + " " + c.r.en("flood_region", s.region) + " (" +
          c.r.en("flood_level", s.level_code) + " since " +
          val(s.since, "since") + ")",
  };
}

std::vector<std::string> mt43_typhoon(const Ctx& c) {
  const Spec& s = c.s;
  // W1/W2 code 0 is "unknown" (Table 4.1.2-47), never 0 m/s.
  auto wind = [](const std::optional<int64_t>& v, const char* missing) {
    if (!v) return std::string(missing);
    if (*v == 0) return std::string("Unknown");
    return num(*v) + "m/s";
  };
  std::string gust;
  if (s.gust_ms) gust = "(Gust " + wind(s.gust_ms, "") + ")";
  // Bt/Du (base time + elapsed hours) distinguish analysis /
  // estimate / forecast steps that share the At header time;
  // shown only when a satellite frame supplied them.
  std::string base;
  if (s.base_time) {
    base = "|Base:" + *s.base_time + " JST";
    if (s.elapsed_hours) base += "|+" + num(*s.elapsed_hours) + "h";
  }
  return {
      "[[TYPHOON INFO]] " + val(s.time, "time") + " (Q.3h)",
      // Python order: name|pressure|wind|position|movement;
      // satellite-only reference/scale/intensity follow.
      "[TY No." + val_num(s.number, "number") + "] " + val(s.name, "name") +
          "|Central Pressure:" +
          (s.pressure_hpa ? num(*s.pressure_hpa)
                          : std::string("(pressure missing)")) +
          "hPa|Max Sustained Winds:" +
          wind(s.wind_ms, "(wind missing)m/s") + gust + "|Position:(" +
          val(s.latitude, "latitude") + c.lat_hemi() + ", " +
          val(s.longitude, "longitude") + c.lon_hemi() +
          ")|Movement:" + val(s.movement, "movement") + "|" +
          c.r.en("typhoon_reference_time", s.reference_time) + base +
          "|" + c.r.en("typhoon_scale", s.scale) + "|" +
          c.r.en("typhoon_intensity", s.intensity),
  };
}

std::vector<std::string> mt43_marine(const Ctx& c) {
  const Spec& s = c.s;
  // Title line carries MARINE WARNING + time + [DCR]; content
  // lines follow the JPEQ weather syntax (2026-12-17, YNGMT):
  // [MW] <Lv.n> <kind>: <area>, wind kinds as 3+1 levels so
  // the scale is graspable in English; fog/icing/swell by name.
  std::string kind;
  if (!s.warning) {
    kind = c.r.en("marine_warning_code", s.warning);
  } else {
    switch (*s.warning) {
      case 0: kind = "<LIFTED>"; break;
      case 10: kind = "Icing"; break;
      case 11: kind = "Dense fog"; break;
      case 12: kind = "Swell"; break;
      case 20: kind = "<Lv.1> Wind"; break;
      case 21: kind = "<Lv.2> Gale"; break;
      case 22: kind = "<Lv.3> Storm"; break;
      case 23: kind = "<Lv.4> Typhoon"; break;
      default: kind = c.r.en("marine_warning_code", s.warning); break;
    }
  }
  return {
      "[[MARINE WARNING]] " + val(s.time, "time"),
      "[MW] " + kind + ": " + c.r.en("marine_region", s.region),
  };
}

// empty_list_falls_back: generic MT44 uses `prefectures or
// [prefecture]` in the Python reference, while J-ALERT only falls
// back when the list is absent entirely.  Keep both behaviours.
std::string prefecture_areas(const Renderer& r, const Spec& s,
                             bool empty_list_falls_back) {
  std::vector<int64_t> prefs;
  if (s.has_prefectures &&
      !(empty_list_falls_back && s.prefectures.empty()))
    prefs = s.prefectures;
  else if (s.prefecture) prefs = {*s.prefecture};
  std::string out;
  bool any = false;
  for (int64_t code : prefs) {
    if (code == 0) continue;
    if (any) out += " | ";
    out += upper_ascii(r.en("dcx_prefecture", code,
                            std::string_view("Prefecture")));
    any = true;
  }
  return any ? out : "(target area missing)";
}

}  // namespace

std::vector<std::string> Renderer::render(const Spec& s) const {
  std::string kind = s.kind.value_or("");
  if (kind.empty() && s.dc) {
    switch (*s.dc) {
      case 1: kind = "mt43_eew"; break;
      case 2: kind = "mt43_hypocenter"; break;
      case 3: kind = "mt43_intensity"; break;
      case 4: kind = "mt43_nankai"; break;
      case 5: kind = "mt43_tsunami"; break;
      case 6: kind = "mt43_nw_pacific_tsunami"; break;
      case 8: kind = "mt43_volcano"; break;
      case 9: kind = "mt43_ashfall"; break;
      case 10: kind = "mt43_weather"; break;
      case 11: kind = "mt43_flood"; break;
      case 12: kind = "mt43_typhoon"; break;
      case 14: kind = "mt43_marine"; break;
      default: break;
    }
  }
  if (kind.empty() && (s.a1 || s.country || s.hazard)) kind = "mt44";

  Ctx c{*this, dict_, s};
  std::vector<std::string> lines;
  bool is_mt43 = true;
  bool is_mt44 = false;

  if (kind == "mt43_eew") lines = mt43_eew(c);
  else if (kind == "mt43_hypocenter") lines = mt43_hypocenter(c);
  else if (kind == "mt43_intensity") lines = mt43_intensity(c);
  else if (kind == "mt43_nankai") lines = mt43_nankai(c);
  else if (kind == "mt43_tsunami") lines = mt43_tsunami(c);
  else if (kind == "mt43_nw_pacific_tsunami") lines = mt43_nw_pacific(c);
  else if (kind == "mt43_volcano") lines = mt43_volcano(c);
  else if (kind == "mt43_ashfall") lines = mt43_ashfall(c);
  else if (kind == "mt43_weather") lines = mt43_weather(c);
  else if (kind == "mt43_flood") lines = mt43_flood(c);
  else if (kind == "mt43_typhoon") lines = mt43_typhoon(c);
  else if (kind == "mt43_marine") lines = mt43_marine(c);
  else if (kind == "mt44_j_alert" || kind == "mt44_l_alert" ||
           kind == "mt44_test" || kind == "mt44" ||
           kind == "mt44_local_government" || kind == "mt44_overseas") {
    is_mt43 = false;
    is_mt44 = true;
    // Title-line rule (2026-12-17, YNGMT): every telegram starts
    // with a [[...]] title line (subscriber delimiter); EEW
    // ([EEW]) and J-ALERT/L-ALERT (<<...>>, their own delimiter)
    // are the exceptions.  No [[J-ALERT]] title line.
    if (kind == "mt44_j_alert") {
      std::string ins = instruction(s).value_or("(Instruction missing)");
      std::string first = ins, rest;
      size_t dot = ins.find(". ");
      if (dot != std::string::npos) {
        first = ins.substr(0, dot + 1);
        rest = ins.substr(dot + 2);
        size_t b = rest.find_first_not_of(" \t");
        size_t e = rest.find_last_not_of(" \t");
        rest = (b == std::string::npos) ? "" : rest.substr(b, e - b + 1);
      }
      std::string first_upper = upper_ascii(first);
      lines.push_back("<<J-ALERT>> " + first_upper + "  " + first_upper);
      if (!rest.empty()) lines.push_back("<<J-ALERT>> " + rest);
      lines.push_back("<<J-ALERT>> " + first_upper);
      lines.push_back("<<J-ALERT>> " + prefecture_areas(*this, s, false));
      // EX8=1 target list (IS-QZSS-DCX-004 4.2.4.2.2): the
      // municipality codes are the actual target; the prefecture
      // line above alone would silently widen it.  Shown only
      // when present, so the reference form is unchanged.
      if (s.has_municipalities && !s.municipalities.empty())
        lines.push_back("<<J-ALERT>> " +
                        codes_join(*this, s.municipalities, true,
                                   "municipalities", "municipality",
                                   true));
      auto extras = mt44_extras(s, "<<J-ALERT>>");
      lines.insert(lines.end(), extras.begin(), extras.end());
      lines.push_back("<<J-ALERT>> " + provider(s.country, s.provider) +
                      " " + val(s.time, "time"));
    } else if (kind == "mt44_l_alert") {
      std::string municipalities = codes_join(
          *this, s.municipalities, s.has_municipalities, "municipalities",
          "municipality", true);
      std::string pref = s.prefecture
                             ? ", " + en("dcx_prefecture", s.prefecture,
                                         std::string_view("Prefecture"))
                             : "";
      lines.push_back("<<L-ALERT>> " +
                      en("dcx_hazard", s.hazard,
                         std::string_view("Hazard type")) +
                      " | " + en("dcx_severity", s.severity,
                               std::string_view("Severity")));
      if (auto ins = instruction(s))
        lines.push_back("<<L-ALERT>> " + *ins);
      lines.push_back("<<L-ALERT>> " + municipalities + pref);
      auto extras = mt44_extras(s, "<<L-ALERT>>");
      lines.insert(lines.end(), extras.begin(), extras.end());
      lines.push_back("<<L-ALERT>> " + provider(s.country, s.provider) +
                      " " + val(s.time, "time"));
    } else if (kind == "mt44_test") {
      if (auto ins = instruction(s))
        lines.push_back("<<J-ALERT>> " + *ins);
      if (s.prefecture)
        lines.push_back("<<J-ALERT>> " +
                        upper_ascii(en("dcx_prefecture", s.prefecture,
                                       std::string_view("Prefecture"))));
      auto extras = mt44_extras(s, "<<J-ALERT>>");
      lines.insert(lines.end(), extras.begin(), extras.end());
      lines.push_back("<<J-ALERT>> " + provider(s.country, s.provider) +
                      " " + val(s.time, "time"));
    } else {
      // Generic MT44.
      std::string heading;
      bool japan = s.country && *s.country == 111;
      if (japan && s.provider && (*s.provider == 2 || *s.provider == 3))
        heading = "<<J-ALERT>>";
      else if (japan && s.provider && *s.provider == 4)
        heading = "<<L-ALERT>>";
      else if (japan)
        heading = "[[LOCAL GOVERNMENT INFO]]";
      else
        heading = "[[DCX INFO]]";
      {
        std::string title = heading;
        if (title.rfind("<<", 0) == 0)
          title = "[[" + title.substr(2, title.size() - 4) + "]]";
        lines.push_back(title + " " + val(s.time, "time"));
      }
      if (s.hazard || s.severity) {
        lines.push_back(heading + " " +
                        en("dcx_hazard", s.hazard,
                           std::string_view("Hazard type")) +
                        " | " + en("dcx_severity", s.severity,
                                 std::string_view("Severity")));
      }
      if (auto ins = instruction(s)) lines.push_back(heading + " " + *ins);
      if (s.has_municipalities && !s.municipalities.empty()) {
        std::string pref = s.prefecture
                               ? ", " + en("dcx_prefecture", s.prefecture,
                                           std::string_view("Prefecture"))
                               : "";
        lines.push_back(heading + " " +
                        codes_join(*this, s.municipalities, true,
                                   "municipalities", "municipality", true) +
                        pref);
      } else if ((s.has_prefectures && !s.prefectures.empty()) ||
                 s.prefecture) {
        lines.push_back(heading + " " + prefecture_areas(*this, s, true));
      }
      if (s.country && *s.country != 111) {
        lines.push_back(heading + " " +
                        en("dcx_country", s.country,
                           std::string_view("Country/region")));
      }
      auto extras = mt44_extras(s, heading);
      lines.insert(lines.end(), extras.begin(), extras.end());
      if (lines.size() <= 1)
        lines.push_back(heading + " (message contents missing)");
      lines.push_back(heading + " " + provider(s.country, s.provider) +
                      " " + val(s.time, "time"));
    }
  } else {
    // Unknown kind/category: preserve every set field visibly,
    // sorted by field name, mirroring the Python reference.  (Bool
    // fields cannot distinguish absent from false in Spec; only a
    // true value is listed.)
    is_mt43 = false;
    std::vector<std::string> parts;
    if (s.dc) parts.push_back(en("dc", s.dc));
    if (s.rc) parts.push_back(en("rc", s.rc));
    if (s.it) parts.push_back(en("it", s.it));
    std::map<std::string, std::string> fields = s.extra;
    auto add_int = [&](const char* k, const std::optional<int64_t>& v) {
      if (v) fields[k] = num(*v);
    };
    auto add_str = [&](const char* k,
                       const std::optional<std::string>& v) {
      if (v) fields[k] = *v;
    };
    auto add_list = [&](const char* k, const std::vector<int64_t>& v,
                        bool present) {
      if (!present) return;
      std::string out = "[";
      for (size_t i = 0; i < v.size(); ++i) {
        if (i) out += ", ";
        out += num(v[i]);
      }
      fields[k] = out + "]";
    };
    add_int("a1", s.a1); add_int("a7", s.a7);
    add_int("b4_bits", s.b4_bits); add_int("country", s.country);
    add_int("depth_code", s.depth_code); add_int("depth_km", s.depth_km);
    add_int("epicenter", s.epicenter); add_int("hazard", s.hazard);
    add_int("hazard_detail", s.hazard_detail); add_int("height", s.height);
    add_int("hours", s.hours); add_int("info", s.info);
    add_int("instruction", s.instruction); add_int("intensity", s.intensity);
    add_int("intensity_upper", s.intensity_upper);
    add_int("latitude_hemisphere", s.latitude_hemisphere);
    add_int("level", s.level); add_int("level_code", s.level_code);
    add_int("library_version", s.library_version);
    add_int("longitude_hemisphere", s.longitude_hemisphere);
    add_int("magnitude_code", s.magnitude_code);
    add_int("notice", s.notice); add_int("number", s.number);
    add_int("old_level", s.old_level); add_int("onset_code", s.onset_code);
    add_int("page", s.page); add_int("pages", s.pages);
    add_int("phenomenon", s.phenomenon);
    add_int("potential", s.potential); add_int("prefecture", s.prefecture);
    add_int("pressure_hpa", s.pressure_hpa); add_int("provider", s.provider);
    add_int("reference_time", s.reference_time); add_int("region", s.region);
    add_int("scale", s.scale); add_int("severity", s.severity);
    add_int("state", s.state); add_int("subcategory", s.subcategory);
    add_int("type", s.type); add_int("volcano", s.volcano);
    add_int("warning", s.warning); add_int("wind_ms", s.wind_ms);
    add_str("arrival", s.arrival);
    add_str("arrival_special", s.arrival_special);
    add_str("headline", s.headline); add_str("headline_ja", s.headline_ja);
    add_str("instruction_library", s.instruction_library);
    add_str("latitude", s.latitude); add_str("longitude", s.longitude);
    add_str("movement", s.movement); add_str("name", s.name);
    add_str("previous", s.previous); add_str("since", s.since);
    add_str("time", s.time);
    add_list("municipalities", s.municipalities, s.has_municipalities);
    add_list("prefectures", s.prefectures, s.has_prefectures);
    add_list("regions", s.regions, s.has_regions);
    if (s.magnitude) {
      fields["magnitude"] =
          fmt_fixed(*s.magnitude, 1);  // Python str(float) x.y
    }
    if (s.assumptive_hypocenter) fields["assumptive_hypocenter"] = "True";
    if (s.ex11) fields["ex11"] = "True";
    if (s.final) fields["final"] = *s.final ? "True" : "False";
    for (const auto& [k, v] : fields) parts.push_back(k + "=" + v);
    if (parts.empty()) parts.push_back("(message contents missing)");
    std::string joined = "[[UNKNOWN INFO]] ";
    for (size_t i = 0; i < parts.size(); ++i) {
      if (i) joined += " | ";
      joined += parts[i];
    }
    lines = {joined};
  }

  // Correction/cancellation token after the header (MT43 It=1/2),
  // where the category template does not already carry its own form.
  if (is_mt43 && s.it && (*s.it == 1 || *s.it == 2) && !lines.empty()) {
    bool built_in = (kind == "mt43_volcano" && *s.it == 1) ||
                    ((kind == "mt43_eew" || kind == "mt43_tsunami") &&
                     *s.it == 2);
    if (!built_in) {
      std::string token = (*s.it == 1)
                              ? phrase("mt43_phrase", "correction",
                                       "<CORRECTION>")
                              : phrase("mt43_phrase", "cancellation",
                                       "<CANCELLED>");
      std::string& first = lines[0];
      size_t close = std::string::npos;
      if (first.rfind("[[", 0) == 0) {
        size_t e = first.find("]]");
        if (e != std::string::npos) close = e + 2;
      } else if (first.rfind("<<", 0) == 0) {
        size_t e = first.find(">>");
        if (e != std::string::npos) close = e + 2;
      } else if (!first.empty() && first[0] == '[') {
        size_t e = first.find(']');
        if (e != std::string::npos) close = e + 1;
      }
      if (close != std::string::npos) {
        size_t rest = first.find_first_not_of(' ', close);
        std::string tail =
            rest == std::string::npos ? "" : first.substr(rest);
        first = first.substr(0, close) + " " + token +
                (tail.empty() ? "" : " " + tail);
      } else {
        first = token + " " + first;
      }
    }
  }

  // MT44 update / all-clear token (A1=2/3).
  if (is_mt44 && s.a1 && (*s.a1 == 2 || *s.a1 == 3) && !lines.empty()) {
    std::string token = (*s.a1 == 2)
                            ? phrase("dcx_phrase", "update", "<UPDATE>")
                            : phrase("dcx_phrase", "all_clear", "<ALL CLEAR>");
    std::string& first = lines[0];
    size_t close = std::string::npos;
    if (first.rfind("[[", 0) == 0) {
      size_t e = first.find("]]");
      if (e != std::string::npos) close = e + 2;
    } else if (first.rfind("<<", 0) == 0) {
      size_t e = first.find(">>");
      if (e != std::string::npos) close = e + 2;
    }
    if (close != std::string::npos) {
      size_t rest = first.find_first_not_of(' ', close);
      std::string tail = rest == std::string::npos ? "" : first.substr(rest);
      first = first.substr(0, close) + " " + token +
              (tail.empty() ? "" : " " + tail);
    } else {
      first = token + " " + first;
    }
  }

  // Vn=0 occurs on readable broadcast frames (and empty DCX, which is
  // suppressed before rendering); only unknown newer versions are marked.
  if (s.vn && *s.vn > 1) {
    std::string marking = replace_all(
        phrase("mt43_phrase", "unsupported_version",
               "[[UNSUPPORTED VERSION]] Vn={Vn}"),
        "{Vn}", num(*s.vn));
    if (lines.empty()) lines = {marking};
    else lines[0] = marking + " " + lines[0];
  }

  if (is_test(s)) {
    std::string prefix = phrase(
        kind.rfind("mt43", 0) == 0 ? "mt43_phrase" : "dcx_phrase",
        "test_prefix", "[[TEST]]");
    for (std::string& line : lines) line = prefix + " " + line;
  }
  return lines;
}

}  // namespace jpeq_lite

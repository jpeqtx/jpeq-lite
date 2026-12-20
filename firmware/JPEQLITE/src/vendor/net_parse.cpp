// net_parse.cpp -- see net_parse.h.  Python line numbers refer to
// jpeq_tx_yakitama_40.py (v4.0 candidate, the input authority).
#include "jpeq_lite/net_parse.h"

#include "json_min.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace jpeq_lite {
namespace {

std::string trim(const std::string& s) {
  std::size_t b = s.find_first_not_of(" \t\r\n");
  if (b == std::string::npos) return "";
  std::size_t e = s.find_last_not_of(" \t\r\n");
  return s.substr(b, e - b + 1);
}

bool allDigitsSafe(const std::string& s) {
  return !s.empty() && s.size() <= 18 &&
         std::all_of(s.begin(), s.end(),
                     [](char c) { return c >= '0' && c <= '9'; });
}

std::optional<double> parseDoubleText(const std::string& text) {
  std::string t = trim(text);
  if (t.empty() || t == "-") return std::nullopt;
  char* endp = nullptr;
  double v = std::strtod(t.c_str(), &endp);
  if (endp == t.c_str() || *endp != '\0' || !std::isfinite(v))
    return std::nullopt;
  return v;
}

std::optional<int> parseIntText(const std::string& text) {
  auto v = parseDoubleText(text);
  if (!v) return std::nullopt;
  return static_cast<int>(*v);
}

// JST display "YYYY/MM/DD HH:MM" (+":SS" when with_seconds) from epoch.
std::string jstDisplay(int64_t epoch, bool with_seconds) {
  std::string base = formatJst(epoch, true);
  if (!with_seconds) return base;
  int64_t rem = (epoch + 9 * 3600) % 86400;
  if (rem < 0) rem += 86400;
  char buf[8];
  std::snprintf(buf, sizeof(buf), ":%02lld",
                static_cast<long long>(rem % 60));
  return base + buf;
}

// ReportDateTime (ISO8601) -> JST display pair; empty when absent.
void fillReportDisplay(const std::string& iso, std::string& display,
                       std::string& hhmm) {
  if (auto epoch = parseIso8601ToEpoch(trim(iso))) {
    display = jstDisplay(*epoch, false);
    hhmm = formatJst(*epoch, false);
  }
}

int gradeRank(const std::string& grade) {
  if (grade == "MajorWarning") return 3;
  if (grade == "Warning") return 2;
  if (grade == "Advisory" || grade == "Watch") return 1;
  return 0;
}

std::string tsunamiFacetName(const std::string& name_jp, int code) {
  if (code > 0) return "r" + std::to_string(code);
  if (auto joined = tsunamiRegionCodeForName(name_jp))
    return "r" + std::to_string(*joined);
  return "rname" + hashHex(name_jp);
}

CrossIdentity eqIdentity(const EqReport& report,
                         std::optional<int> xml_epicenter_code) {
  CrossIdentity id;
  auto epoch = parseTimeToEpoch(report.time_display);
  std::string subject;
  std::string int_subject;
  if (epoch) {
    std::string minute = utcMinuteKeyFromEpoch(*epoch);
    // Prefer the name-table code (proven against the satellite
    // epicenter table); the XML Area Code is used only when the
    // name does not join.
    std::optional<int> code =
        epicenterCodeForName(report.hypocenter_name_jp);
    if (!code) code = xml_epicenter_code;
    // Unknown-hypocenter spellings differ per source (P2P empty
    // vs Wolfx investigating, 2026-12-18 21:55 PRELIM pair);
    // normalize so the copies collide on minute+facets.
    std::string name = report.hypocenter_name_jp;
    if (name.find("調査中") != std::string::npos || name == "不明")
      name.clear();
    subject = eqSubject(minute, code, name);
    int_subject = "eqint|" + minute;
  } else if (!report.event_id.empty()) {
    subject = "eq|net|" + report.event_id;
    int_subject = subject;
  } else {
    return id;
  }
  if (report.cancelled) {
    id.clear_subjects = true;
    id.add(subject, "state", "cancelled");
    if (int_subject != subject) id.add(int_subject, "state", "cancelled");
    return id;
  }
  id.add(subject, "hypo",
         magnitudeFacetValue(report.magnitude, report.magnitude_over10));
  if (report.max_scale > 0)
    id.add(int_subject, "int", eqIntensityFacetValue(report.max_scale));
  return id;
}

void fillEqMagnitudeDepthCoords(EqReport& report,
                                std::optional<double> magnitude,
                                std::optional<double> depth,
                                std::optional<double> lat,
                                std::optional<double> lon) {
  if (magnitude && *magnitude > 10.0) report.magnitude_over10 = true;
  else if (magnitude && *magnitude >= 0) report.magnitude = magnitude;
  if (depth && *depth > 500) report.depth_over500 = true;
  else if (depth && *depth > 0) report.depth_km = depth;
  else if (depth && *depth == 0) report.depth_very_shallow = true;
  if (lat && lon && *lat >= -90 && *lat <= 90 && *lon >= -180 &&
      *lon <= 180) {
    report.latitude = lat;
    report.longitude = lon;
  }
}

}  // namespace

// ---- XmlSax -------------------------------------------------------------

namespace {

std::string localName(const std::string& raw) {
  std::size_t colon = raw.rfind(':');
  return colon == std::string::npos ? raw : raw.substr(colon + 1);
}

void appendUtf8(std::string& out, uint32_t cp) {
  if (cp < 0x80) {
    out += static_cast<char>(cp);
  } else if (cp < 0x800) {
    out += static_cast<char>(0xC0 | (cp >> 6));
    out += static_cast<char>(0x80 | (cp & 0x3F));
  } else if (cp < 0x10000) {
    out += static_cast<char>(0xE0 | (cp >> 12));
    out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    out += static_cast<char>(0x80 | (cp & 0x3F));
  } else {
    out += static_cast<char>(0xF0 | (cp >> 18));
    out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
    out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    out += static_cast<char>(0x80 | (cp & 0x3F));
  }
}

// Decode XML entities; false on an unknown/malformed reference.
bool decodeEntities(std::string_view in, std::string& out) {
  out.clear();
  for (std::size_t i = 0; i < in.size();) {
    if (in[i] != '&') {
      out += in[i++];
      continue;
    }
    std::size_t semi = in.find(';', i);
    if (semi == std::string_view::npos || semi - i > 12) return false;
    std::string_view ent = in.substr(i + 1, semi - i - 1);
    if (ent == "amp") out += '&';
    else if (ent == "lt") out += '<';
    else if (ent == "gt") out += '>';
    else if (ent == "quot") out += '"';
    else if (ent == "apos") out += '\'';
    else if (ent.size() > 1 && ent[0] == '#') {
      uint32_t cp = 0;
      bool hex = ent.size() > 2 && (ent[1] == 'x' || ent[1] == 'X');
      std::string_view digits = ent.substr(hex ? 2 : 1);
      if (digits.empty()) return false;
      for (char c : digits) {
        cp *= hex ? 16 : 10;
        if (c >= '0' && c <= '9') cp += static_cast<uint32_t>(c - '0');
        else if (hex && c >= 'a' && c <= 'f')
          cp += static_cast<uint32_t>(c - 'a' + 10);
        else if (hex && c >= 'A' && c <= 'F')
          cp += static_cast<uint32_t>(c - 'A' + 10);
        else return false;
        if (cp > 0x10FFFF) return false;
      }
      appendUtf8(out, cp);
    } else {
      return false;
    }
    i = semi + 1;
  }
  return true;
}

}  // namespace

bool XmlSax::feed(std::string_view chunk) {
  if (!ok_) return false;
  total_bytes_ += chunk.size();
  if (total_bytes_ > max_input_bytes_) {
    ok_ = false;
    return false;
  }
  if (pending_.empty()) {
    std::string_view buf = chunk;
    if (!process(buf, false)) return false;
    pending_.assign(buf);  // incomplete tail only
    return true;
  }
  pending_.append(chunk);
  std::string_view buf(pending_);
  if (!process(buf, false)) return false;
  pending_.erase(0, pending_.size() - buf.size());
  return true;
}

bool XmlSax::finish() {
  if (!ok_) return false;
  std::string_view buf(pending_);
  if (!process(buf, true)) return false;
  pending_.clear();
  if (!stack_.empty()) {
    ok_ = false;
    return false;
  }
  return ok_;
}

bool XmlSax::process(std::string_view& buf, bool final) {
  auto advance = [&](std::size_t n) { buf = buf.substr(n); };
  while (true) {
    if (buf.empty()) return true;
    if (buf[0] != '<') {
      std::size_t lt = buf.find('<');
      if (lt == std::string::npos) {
        if (!final && buf.size() <= 8192) return true;  // wait for more
        // Flush all but a tail that could hold a split entity.
        std::size_t flush = final ? buf.size()
                                   : buf.size() - 16;
        std::string decoded;
        if (!decodeEntities(buf.substr(0, flush),
                            decoded)) {
          ok_ = false;
          return false;
        }
        if (handler_.on_text && !decoded.empty()) handler_.on_text(decoded);
        advance(flush);
        if (!final) return true;
        continue;
      }
      std::string decoded;
      if (!decodeEntities(buf.substr(0, lt),
                          decoded)) {
        ok_ = false;
        return false;
      }
      if (handler_.on_text && !decoded.empty()) handler_.on_text(decoded);
      advance(lt);
      continue;
    }
    // Markup.  Comments / CDATA / PI / declarations first.
    auto starts = [&](const char* prefix) {
      std::size_t n = std::char_traits<char>::length(prefix);
      return buf.size() >= n && buf.compare(0, n, prefix) == 0;
    };
    auto could_start = [&](const char* prefix) {
      std::size_t n = std::char_traits<char>::length(prefix);
      return buf.size() < n &&
             std::string_view(prefix).substr(0, buf.size()) == buf;
    };
    if (starts("<!--") || starts("<![CDATA[") || starts("<?") ||
        starts("<!")) {
      const char* closer = starts("<!--") ? "-->"
                           : starts("<![CDATA[") ? "]]>"
                           : starts("<?") ? "?>"
                                          : ">";
      std::size_t open_len = starts("<!--") ? 4
                             : starts("<![CDATA[") ? 9
                             : starts("<?") ? 2
                                            : 2;
      std::size_t end = buf.find(closer, open_len);
      if (end == std::string::npos) {
        // Comment/PI/CDATA bodies are buffered until their closer;
        // cap that buffer well below the input cap.
        if (final || buf.size() > 64 * 1024) {
          ok_ = false;
          return false;
        }
        return true;  // wait for more
      }
      if (starts("<![CDATA[") && handler_.on_text &&
          end > open_len)
        handler_.on_text(
            buf.substr(open_len, end - open_len));
      advance(end + std::char_traits<char>::length(closer));
      continue;
    }
    if (!final &&
        (could_start("<!--") || could_start("<![CDATA[") ||
         could_start("<?")))
      return true;
    // Ordinary tag: find '>' outside quotes.
    std::size_t gt = std::string::npos;
    char quote = 0;
    for (std::size_t i = 1; i < buf.size(); ++i) {
      char c = buf[i];
      if (quote) {
        if (c == quote) quote = 0;
      } else if (c == '"' || c == '\'') {
        quote = c;
      } else if (c == '>') {
        gt = i;
        break;
      } else if (c == '<') {
        ok_ = false;  // '<' inside a tag
        return false;
      }
    }
    if (gt == std::string::npos) {
      if (final || buf.size() > kMaxTagBytes) {
        ok_ = false;
        return false;
      }
      return true;
    }
    std::string tag(buf.substr(1, gt - 1));
    advance(gt + 1);
    if (!tag.empty() && tag[0] == '/') {
      std::string raw = trim(tag.substr(1));
      if (stack_.empty() || stack_.back() != raw) {
        ok_ = false;
        return false;
      }
      stack_.pop_back();
      if (handler_.on_end) handler_.on_end(localName(raw));
      continue;
    }
    bool self_closing = !tag.empty() && tag.back() == '/';
    if (self_closing) tag.pop_back();
    // Element name, then attributes.
    std::size_t pos = 0;
    while (pos < tag.size() && tag[pos] != ' ' && tag[pos] != '\t' &&
           tag[pos] != '\r' && tag[pos] != '\n')
      ++pos;
    std::string raw_name = tag.substr(0, pos);
    if (raw_name.empty()) {
      ok_ = false;
      return false;
    }
    Attrs attrs;
    while (pos < tag.size()) {
      while (pos < tag.size() &&
             (tag[pos] == ' ' || tag[pos] == '\t' || tag[pos] == '\r' ||
              tag[pos] == '\n'))
        ++pos;
      if (pos >= tag.size()) break;
      std::size_t eq = tag.find('=', pos);
      if (eq == std::string::npos) {
        ok_ = false;
        return false;
      }
      std::string attr_name = trim(tag.substr(pos, eq - pos));
      pos = eq + 1;
      while (pos < tag.size() && (tag[pos] == ' ' || tag[pos] == '\t'))
        ++pos;
      if (pos >= tag.size() || (tag[pos] != '"' && tag[pos] != '\'')) {
        ok_ = false;
        return false;
      }
      char q = tag[pos++];
      std::size_t close = tag.find(q, pos);
      if (close == std::string::npos) {
        ok_ = false;
        return false;
      }
      std::string value;
      if (!decodeEntities(
              std::string_view(tag).substr(pos, close - pos), value)) {
        ok_ = false;
        return false;
      }
      pos = close + 1;
      std::string local_attr = localName(attr_name);
      if (local_attr == "type") attrs.type = value;
      else if (local_attr == "codeType") attrs.code_type = value;
      else if (local_attr == "unit") attrs.unit = value;
      else if (local_attr == "condition") attrs.condition = value;
      else if (local_attr == "href") attrs.href = value;
    }
    if (stack_.size() >= kMaxDepth) {
      ok_ = false;
      return false;
    }
    std::string local = localName(raw_name);
    if (handler_.on_start) handler_.on_start(local, attrs);
    if (self_closing) {
      if (handler_.on_end) handler_.on_end(local);
    } else {
      stack_.push_back(raw_name);
    }
  }
}

// ---- Atom + processed ids -------------------------------------------------

std::optional<std::vector<AtomEntry>> scanAtomEntries(
    std::string_view xml, std::size_t cap, std::size_t* dropped) {
  return scanAtomEntriesFiltered(xml, cap, {}, dropped);
}

std::optional<std::vector<AtomEntry>> scanAtomEntriesFiltered(
    std::string_view xml, std::size_t cap,
    const std::vector<std::string>& href_substrings,
    std::size_t* dropped, bool latest_per_code_region) {
  std::vector<AtomEntry> entries;
  std::size_t dropped_count = 0;
  bool in_entry = false;
  AtomEntry current;
  std::string text;
  XmlSax::Handler handler;
  handler.on_start = [&](const std::string& name, const XmlSax::Attrs& a) {
    text.clear();
    if (name == "entry") {
      in_entry = true;
      current = AtomEntry{};
    } else if (in_entry && name == "link" && current.href.empty()) {
      current.href = a.href;
    }
  };
  handler.on_text = [&](std::string_view t) {
    if (text.size() < 1024) text.append(t.substr(0, 1024 - text.size()));
  };
  handler.on_end = [&](const std::string& name) {
    if (!in_entry) return;
    if (name == "id" && current.id.empty()) current.id = trim(text);
    else if (name == "updated" && current.updated.empty())
      current.updated = trim(text);
    else if (name == "entry") {
      in_entry = false;
      const std::string* matched = nullptr;
      for (const auto& sub : href_substrings)
        if (current.href.find(sub) != std::string::npos) matched = &sub;
      bool keep = href_substrings.empty() || matched != nullptr;
      if (!keep) {
        // filtered out: not counted as dropped
      } else if (latest_per_code_region && matched != nullptr) {
        // Group key: matched code + trailing _NNNNNN region.
        std::string group = *matched;
        std::size_t us = current.href.rfind('_');
        if (us != std::string::npos) group += current.href.substr(us, 7);
        bool replaced = false;
        for (auto& kept : entries) {
          std::string kept_group = *matched;
          // Recompute the kept entry's group from its own href.
          const std::string* kept_matched = nullptr;
          for (const auto& sub : href_substrings)
            if (kept.href.find(sub) != std::string::npos)
              kept_matched = &sub;
          if (kept_matched == nullptr) continue;
          kept_group = *kept_matched;
          std::size_t kus = kept.href.rfind('_');
          if (kus != std::string::npos)
            kept_group += kept.href.substr(kus, 7);
          if (kept_group == group) {
            if (current.updated > kept.updated) kept = current;
            replaced = true;
            break;
          }
        }
        if (!replaced) {
          if (entries.size() < cap) entries.push_back(current);
          else ++dropped_count;
        }
      } else if (entries.size() < cap) {
        entries.push_back(current);
      } else {
        ++dropped_count;
      }
    }
    text.clear();
  };
  // Atom feeds: extra_l.xml is ~2.5 MiB, above the 1 MiB telegram
  // cap (fetch cap is 3 MiB).  SAX state is bounded (tag/depth/text
  // caps), so the feed scan gets its own input cap; telegram
  // parsers keep the 1 MiB default.
  XmlSax sax(handler, 4 * 1024 * 1024);
  if (!sax.feed(xml) || !sax.finish()) return std::nullopt;
  if (dropped) *dropped = dropped_count;
  return entries;
}

bool ProcessedIds::record(const std::string& id) {
  if (contains(id)) return false;
  uint64_t h = fnv1a64(id);
  if (ring_.size() < cap_) {
    ring_.push_back(h);
  } else if (cap_ > 0) {
    ring_[next_] = h;
    next_ = (next_ + 1) % cap_;
  }
  return true;
}

bool ProcessedIds::contains(const std::string& id) const {
  uint64_t h = fnv1a64(id);
  return std::find(ring_.begin(), ring_.end(), h) != ring_.end();
}

// ---- bounded JSON field extraction (no DOM) -------------------------------
// Single-pass scanner over the frame the caller holds.  Unknown
// subtrees are skipped with a depth cap; strings are capped.
namespace {

struct JsonScan {
  std::string_view s;
  std::size_t pos = 0;
  bool ok = true;
  static constexpr std::size_t kMaxInput = 256 * 1024;
  static constexpr int kMaxDepth = 16;
  static constexpr std::size_t kMaxString = 1024;

  void ws() {
    while (pos < s.size() &&
           (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\n' ||
            s[pos] == '\r'))
      ++pos;
  }
  bool consume(char c) {
    ws();
    if (pos < s.size() && s[pos] == c) {
      ++pos;
      return true;
    }
    return false;
  }
  bool parseString(std::string& out) {
    ws();
    if (pos >= s.size() || s[pos] != '"') return false;
    ++pos;
    out.clear();
    while (pos < s.size()) {
      unsigned char c = static_cast<unsigned char>(s[pos++]);
      if (c == '"') return true;
      if (c < 0x20) return false;
      if (c == '\\') {
        if (pos >= s.size()) return false;
        char e = s[pos++];
        switch (e) {
          case '"': out += '"'; break;
          case '\\': out += '\\'; break;
          case '/': out += '/'; break;
          case 'b': out += '\b'; break;
          case 'f': out += '\f'; break;
          case 'n': out += '\n'; break;
          case 'r': out += '\r'; break;
          case 't': out += '\t'; break;
          case 'u': {
            auto hex4 = [&](uint32_t& v) {
              if (pos + 4 > s.size()) return false;
              v = 0;
              for (int i = 0; i < 4; ++i) {
                char h = s[pos++];
                v <<= 4;
                if (h >= '0' && h <= '9') v |= static_cast<uint32_t>(h - '0');
                else if (h >= 'a' && h <= 'f')
                  v |= static_cast<uint32_t>(h - 'a' + 10);
                else if (h >= 'A' && h <= 'F')
                  v |= static_cast<uint32_t>(h - 'A' + 10);
                else return false;
              }
              return true;
            };
            uint32_t cp;
            if (!hex4(cp)) return false;
            if (cp >= 0xD800 && cp <= 0xDBFF) {
              if (pos + 6 > s.size() || s[pos] != '\\' || s[pos + 1] != 'u')
                return false;
              pos += 2;
              uint32_t lo;
              if (!hex4(lo) || lo < 0xDC00 || lo > 0xDFFF) return false;
              cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
            } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
              return false;
            }
            appendUtf8(out, cp);
            break;
          }
          default: return false;
        }
      } else {
        out += static_cast<char>(c);
      }
      if (out.size() > kMaxString) return false;
    }
    return false;
  }
  // Skip one value.  Depth-capped recursion.
  bool skipValue(int depth = 0) {
    if (depth > kMaxDepth) return false;
    ws();
    if (pos >= s.size()) return false;
    char c = s[pos];
    if (c == '"') {
      std::string ignored;
      return parseString(ignored);
    }
    if (c == '{') {
      ++pos;
      if (consume('}')) return true;
      while (true) {
        std::string key;
        if (!parseString(key) || !consume(':') || !skipValue(depth + 1))
          return false;
        if (consume('}')) return true;
        if (!consume(',')) return false;
      }
    }
    if (c == '[') {
      ++pos;
      if (consume(']')) return true;
      while (true) {
        if (!skipValue(depth + 1)) return false;
        if (consume(']')) return true;
        if (!consume(',')) return false;
      }
    }
    // Number / true / false / null: scan to a delimiter, validate.
    std::size_t start = pos;
    while (pos < s.size() && s[pos] != ',' && s[pos] != '}' &&
           s[pos] != ']' && s[pos] != ' ' && s[pos] != '\t' &&
           s[pos] != '\n' && s[pos] != '\r')
      ++pos;
    std::string_view token = s.substr(start, pos - start);
    if (token == "true" || token == "false" || token == "null") return true;
    return parseDoubleText(std::string(token)).has_value();
  }
  // Read a scalar as text (string unescaped, number as written,
  // bool as true/false, null as empty).  Objects/arrays are
  // skipped and yield empty with *was_container set when given.
  bool readScalarText(std::string& out, bool* was_container = nullptr) {
    ws();
    if (was_container) *was_container = false;
    if (pos >= s.size()) return false;
    char c = s[pos];
    if (c == '"') return parseString(out);
    if (c == '{' || c == '[') {
      if (was_container) *was_container = true;
      out.clear();
      return skipValue();
    }
    std::size_t start = pos;
    while (pos < s.size() && s[pos] != ',' && s[pos] != '}' &&
           s[pos] != ']' && s[pos] != ' ' && s[pos] != '\t' &&
           s[pos] != '\n' && s[pos] != '\r')
      ++pos;
    std::string_view token = s.substr(start, pos - start);
    if (token == "null") {
      out.clear();
      return true;
    }
    if (token == "true" || token == "false" ||
        parseDoubleText(std::string(token))) {
      out = std::string(token);
      return true;
    }
    return false;
  }
  bool readBool(bool& out) {
    std::string text;
    if (!readScalarText(text)) return false;
    out = text == "true";
    return true;
  }
  bool readDouble(std::optional<double>& out) {
    std::string text;
    if (!readScalarText(text)) return false;
    out = parseDoubleText(text);
    return true;
  }
  bool readInt(int& out) {
    std::optional<double> v;
    if (!readDouble(v)) return false;
    out = v ? static_cast<int>(*v) : 0;
    return true;
  }
  // Iterate an object; the callback consumes each value (or the
  // value is skipped when the callback returns false without
  // consuming -- callbacks must always consume; see uses below).
  template <typename F>
  bool scanObject(F&& on_key) {
    ws();
    if (pos >= s.size() || s[pos] != '{') return false;
    ++pos;
    if (consume('}')) return true;
    while (true) {
      std::string key;
      if (!parseString(key) || !consume(':')) return false;
      if (!on_key(key)) return false;
      if (consume('}')) return true;
      if (!consume(',')) return false;
    }
  }
  template <typename F>
  bool scanArray(F&& on_item) {
    ws();
    if (pos >= s.size() || s[pos] != '[') return false;
    ++pos;
    if (consume(']')) return true;
    while (true) {
      if (!on_item()) return false;
      if (consume(']')) return true;
      if (!consume(',')) return false;
    }
  }
  bool atEnd() {
    ws();
    return pos == s.size();
  }
};

bool scanHypocenter(JsonScan& js, EqReport& report,
                    std::optional<double>& magnitude,
                    std::optional<double>& depth,
                    std::optional<double>& lat,
                    std::optional<double>& lon) {
  return js.scanObject([&](const std::string& key) {
    if (key == "name") return js.readScalarText(report.hypocenter_name_jp);
    if (key == "magnitude") return js.readDouble(magnitude);
    if (key == "depth") return js.readDouble(depth);
    if (key == "latitude") return js.readDouble(lat);
    if (key == "longitude") return js.readDouble(lon);
    return js.skipValue();
  });
}

bool scanPoints(JsonScan& js, ParsedEq& out) {
  constexpr std::size_t kMaxPoints = 512;
  return js.scanArray([&] {
    EqPoint point;
    bool ok = js.scanObject([&](const std::string& key) {
      if (key == "pref") return js.readScalarText(point.pref_jp);
      if (key == "addr") return js.readScalarText(point.addr_jp);
      if (key == "scale") return js.readInt(point.scale);
      return js.skipValue();
    });
    if (!ok) return false;
    if (out.report.points.size() < kMaxPoints)
      out.report.points.push_back(std::move(point));
    else
      ++out.points_dropped;
    return true;
  });
}

}  // namespace

std::optional<ParsedEq> parseP2pQuakeEq(const std::string& json) {
  if (json.size() > JsonScan::kMaxInput) return std::nullopt;
  JsonScan js{json};
  ParsedEq out;
  std::optional<double> magnitude, depth, lat, lon;
  bool ok = js.scanObject([&](const std::string& key) {
    if (key == "code") return js.readInt(out.code);
    if (key == "_id" || key == "id")
      return js.readScalarText(out.report.event_id);
    if (key == "cancelled" || key == "isCancel")
      return js.readBool(out.report.cancelled);
    if (key == "test") return js.readBool(out.is_test);
    if (key == "issue") {
      return js.scanObject([&](const std::string& k2) {
        if (k2 == "type")
          return js.readScalarText(out.report.issue_type);
        if (k2 == "correct")
          return js.readScalarText(out.report.issue_correct);
        return js.skipValue();
      });
    }
    if (key == "isCorrection" || key == "correction")
      return js.readBool(out.report.correction);
    if (key == "earthquake") {
      return js.scanObject([&](const std::string& k2) {
        if (k2 == "time") return js.readScalarText(out.report.time_display);
        if (k2 == "maxScale") return js.readInt(out.report.max_scale);
        if (k2 == "domesticTsunami")
          return js.readScalarText(out.report.domestic_tsunami);
        if (k2 == "hypocenter")
          return scanHypocenter(js, out.report, magnitude, depth, lat, lon);
        return js.skipValue();
      });
    }
    if (key == "points") return scanPoints(js, out);
    return js.skipValue();
  });
  if (!ok || !js.atEnd() || out.is_test) return std::nullopt;
  if (out.code != 551 && out.code != 554) return std::nullopt;
  out.report.preliminary =
      out.code == 554 || out.report.issue_type == "ScalePrompt";
  // issue.correct: None/Unknown mean no correction; ScaleOnly /
  // DestinationOnly / ScaleAndDestination are corrections.
  if (!out.report.issue_correct.empty() &&
      out.report.issue_correct != "None" &&
      out.report.issue_correct != "Unknown")
    out.report.correction = true;
  fillEqMagnitudeDepthCoords(out.report, magnitude, depth, lat, lon);
  out.report.cross = eqIdentity(out.report, std::nullopt);
  return out;
}

std::vector<ParsedEq> parseWolfxEqList(const std::string& json) {
  // Wolfx jma_eqlist.json: {"No1": {...}, ..., "No50": {...},
  // "md5": ...}.  The API has no "jma_eq" WebSocket type; this
  // list is the earthquake redundancy route (Python
  // wolfx_eqlist_entry_to_internal_eq).  No observation points.
  std::vector<std::pair<int, ParsedEq>> indexed;
  if (json.size() > JsonScan::kMaxInput) return {};
  JsonScan js{json};
  bool ok = js.scanObject([&](const std::string& key) {
    int index = 0;
    if (key.size() > 2 && key.compare(0, 2, "No") == 0)
      index = std::atoi(key.c_str() + 2);
    if (index < 1 || index > 50) return js.skipValue();
    ParsedEq out;
    out.code = 551;
    std::string event_id, time_full, time_short, shindo, depth_text,
        magnitude_text, lat_text, lon_text, info;
    bool eok = js.scanObject([&](const std::string& k2) {
      if (k2 == "EventID") return js.readScalarText(event_id);
      if (k2 == "time_full") return js.readScalarText(time_full);
      if (k2 == "time") return js.readScalarText(time_short);
      if (k2 == "location")
        return js.readScalarText(out.report.hypocenter_name_jp);
      if (k2 == "magnitude") return js.readScalarText(magnitude_text);
      if (k2 == "shindo") return js.readScalarText(shindo);
      if (k2 == "depth") return js.readScalarText(depth_text);
      if (k2 == "latitude") return js.readScalarText(lat_text);
      if (k2 == "longitude") return js.readScalarText(lon_text);
      if (k2 == "info") return js.readScalarText(info);
      return js.skipValue();
    });
    if (!eok) return false;
    if (event_id.empty() || out.report.hypocenter_name_jp.empty())
      return true;  // unused slot
    out.report.event_id = "wolfx-" + event_id;
    out.report.time_display = !time_full.empty() ? time_full : time_short;
    // shindo: "1".."4", "5-"/"5+", "6-"/"6+", "7" (official strings).
    std::string s = trim(shindo);
    out.report.max_scale =
        s == "1" ? 10 : s == "2" ? 20 : s == "3" ? 30 : s == "4" ? 40
        : (s == "5-" || s == "5弱") ? 45
        : (s == "5+" || s == "5強") ? 50
        : (s == "6-" || s == "6弱") ? 55
        : (s == "6+" || s == "6強") ? 60
        : s == "7" ? 70 : 0;
    std::optional<double> depth;
    {
      const char* p = depth_text.c_str();
      char* endp = nullptr;
      double v = std::strtod(p, &endp);
      if (endp != p) depth = v;
    }
    fillEqMagnitudeDepthCoords(out.report, parseDoubleText(magnitude_text),
                               depth, parseDoubleText(lat_text),
                               parseDoubleText(lon_text));
    out.report.no_tsunami_threat =
        info.find("津波の心配はありません") != std::string::npos;
    out.report.cross = eqIdentity(out.report, std::nullopt);
    indexed.emplace_back(index, std::move(out));
    return true;
  });
  if (!ok || !js.atEnd()) return {};
  std::sort(indexed.begin(), indexed.end(),
            [](const auto& a, const auto& b) { return a.first < b.first; });
  std::vector<ParsedEq> out;
  for (auto& [index, parsed] : indexed) out.push_back(std::move(parsed));
  return out;
}

std::optional<ParsedTsunami> parseP2pQuakeTsunami(const std::string& json) {
  if (json.size() > JsonScan::kMaxInput) return std::nullopt;
  JsonScan js{json};
  ParsedTsunami out;
  int code = 0;
  constexpr std::size_t kMaxAreas = 128;
  bool ok = js.scanObject([&](const std::string& key) {
    if (key == "code") return js.readInt(code);
    if (key == "_id" || key == "id")
      return js.readScalarText(out.event_id);
    if (key == "cancelled") return js.readBool(out.cancelled);
    if (key == "issue") {
      return js.scanObject([&](const std::string& k2) {
        if (k2 == "time") return js.readScalarText(out.issue_display);
        return js.skipValue();
      });
    }
    if (key == "earthquake") {
      return js.scanObject([&](const std::string& k2) {
        if (k2 == "hypocenter") {
          return js.scanObject([&](const std::string& k3) {
            if (k3 == "name")
              return js.readScalarText(out.hypocenter_name_jp);
            if (k3 == "magnitude") return js.readDouble(out.magnitude);
            return js.skipValue();
          });
        }
        return js.skipValue();
      });
    }
    if (key == "areas") {
      return js.scanArray([&] {
        TsunamiArea area;
        bool aok = js.scanObject([&](const std::string& k2) {
          if (k2 == "name") return js.readScalarText(area.name_jp);
          if (k2 == "grade") return js.readScalarText(area.grade);
          if (k2 == "height" || k2 == "maxHeight") {
            std::string v;
            if (!js.readScalarText(v)) return false;
            if (area.height.empty()) area.height = v;
            return true;
          }
          if (k2 == "arrival" || k2 == "arrivalTime") {
            std::string v;
            if (!js.readScalarText(v)) return false;
            if (area.arrival.empty()) area.arrival = v;
            return true;
          }
          if (k2 == "immediate") return js.readBool(area.immediate);
          return js.skipValue();
        });
        if (!aok) return false;
        if (out.areas.size() < kMaxAreas) {
          out.areas.push_back(std::move(area));
          out.area_codes.push_back(0);
        }
        return true;
      });
    }
    return js.skipValue();
  });
  if (!ok || !js.atEnd() || code != 552) return std::nullopt;
  // issue.time may be ISO8601; normalize to JST display when so.
  if (auto epoch = parseIso8601ToEpoch(trim(out.issue_display)))
    out.issue_display = jstDisplay(*epoch, false);
  return out;
}

// ---- XML telegram parsers -------------------------------------------------
namespace {

// Path-tracking SAX collector: callbacks receive the full local-name
// path (root first), the element's attributes, and its captured
// text (capped 1 KB).  Memory is O(depth + captured text).
struct SaxCollector {
  std::vector<std::string> path;
  std::vector<XmlSax::Attrs> attrs_stack;
  std::string text;
  std::function<void(const std::vector<std::string>&,
                     const XmlSax::Attrs&)> on_start;
  std::function<void(const std::vector<std::string>&,
                     const XmlSax::Attrs&, const std::string&)> on_end;

  bool run(std::string_view xml) {
    XmlSax::Handler handler;
    handler.on_start = [&](const std::string& name,
                           const XmlSax::Attrs& attrs) {
      path.push_back(name);
      attrs_stack.push_back(attrs);
      text.clear();
      if (on_start) on_start(path, attrs);
    };
    handler.on_text = [&](std::string_view t) {
      if (text.size() < 1024) text.append(t.substr(0, 1024 - text.size()));
    };
    handler.on_end = [&](const std::string& /*name*/) {
      if (on_end) on_end(path, attrs_stack.back(), text);
      path.pop_back();
      attrs_stack.pop_back();
      text.clear();
    };
    XmlSax sax(handler);
    return sax.feed(xml) && sax.finish();
  }
};

bool pathEnds(const std::vector<std::string>& path,
              std::initializer_list<const char*> tail) {
  if (path.size() < tail.size()) return false;
  std::size_t off = path.size() - tail.size();
  std::size_t i = 0;
  for (const char* want : tail) {
    if (path[off + i++] != want) return false;
  }
  return true;
}

bool pathHas(const std::vector<std::string>& path, const char* name) {
  return std::find(path.begin(), path.end(), name) != path.end();
}

struct HeadFields {
  std::string title;
  std::string report_date_time;
  std::string event_id;
  std::string info_type;
  std::string control_status;
};

// Shared Head/Control capture; returns true when the element was
// one of those.
bool captureHead(const std::vector<std::string>& path,
                 const std::string& text, HeadFields& head) {
  if (pathEnds(path, {"Head", "Title"})) head.title = trim(text);
  else if (pathEnds(path, {"Head", "ReportDateTime"}))
    head.report_date_time = trim(text);
  else if (pathEnds(path, {"Head", "EventID"})) head.event_id = trim(text);
  else if (pathEnds(path, {"Head", "InfoType"})) head.info_type = trim(text);
  else if (pathEnds(path, {"Control", "Status"}))
    head.control_status = trim(text);
  else return false;
  return true;
}

int intensityScaleFromText(const std::string& text) {
  // JMA intensity text -> P2PQuake scale (Python _INTENSITY_MAP).
  std::string t = trim(text);
  if (t == "1") return 10;
  if (t == "2") return 20;
  if (t == "3") return 30;
  if (t == "4") return 40;
  if (t == "5-" || t == "5弱") return 45;
  if (t == "5+" || t == "5強") return 50;
  if (t == "6-" || t == "6弱") return 55;
  if (t == "6+" || t == "6強") return 60;
  if (t == "7") return 70;
  return 0;
}

}  // namespace

std::optional<ParsedEq> parseVxseEq(std::string_view xml) {
  // VXSE51/52/53 family.  Field extraction follows the Python
  // VXSE51 parser (line 6108) generalized to the family: Head,
  // Earthquake OriginTime/Hypocenter/Magnitude, Intensity
  // Observation MaxInt + Pref points, comment tsunami wording.
  ParsedEq out;
  HeadFields head;
  std::string origin_iso;
  std::string coordinate;
  std::optional<double> magnitude;
  std::optional<int> xml_ep_code;
  std::string current_pref;
  int current_pref_scale = 0;
  bool in_pref = false;
  SaxCollector collector;
  collector.on_start = [&](const std::vector<std::string>& path,
                           const XmlSax::Attrs&) {
    if (pathEnds(path, {"Observation", "Pref"})) {
      in_pref = true;
      current_pref.clear();
      current_pref_scale = 0;
    }
  };
  collector.on_end = [&](const std::vector<std::string>& path,
                         const XmlSax::Attrs&, const std::string& text) {
    if (captureHead(path, text, head)) return;
    if (pathEnds(path, {"Earthquake", "OriginTime"}))
      origin_iso = trim(text);
    else if (pathEnds(path, {"Hypocenter", "Area", "Name"}))
      out.report.hypocenter_name_jp = trim(text);
    else if (pathEnds(path, {"Hypocenter", "Area", "Code"})) {
      if (auto v = parseIntText(text)) xml_ep_code = v;
    } else if (pathEnds(path, {"Hypocenter", "Area", "Coordinate"}))
      coordinate = trim(text);
    else if (pathEnds(path, {"Earthquake", "Magnitude"}))
      magnitude = parseDoubleText(text);
    else if (pathEnds(path, {"Observation", "MaxInt"}))
      out.report.max_scale = intensityScaleFromText(text);
    else if (pathEnds(path, {"Pref", "Name"}))
      current_pref = trim(text);
    else if (pathHas(path, "Pref") && path.back() == "MaxInt")
      current_pref_scale =
          std::max(current_pref_scale, intensityScaleFromText(text));
    else if (pathEnds(path, {"Observation", "Pref"})) {
      if (in_pref && !current_pref.empty() &&
          out.report.points.size() < 512)
        out.report.points.push_back(
            EqPoint{current_pref, "", current_pref_scale});
      in_pref = false;
    } else if (path.back() == "Text") {
      if (text.find("津波の心配はありません") != std::string::npos)
        out.report.domestic_tsunami = "None";
    }
  };
  if (!collector.run(xml)) return std::nullopt;
  out.is_test =
      !head.control_status.empty() && head.control_status != "通常";
  out.report.event_id = head.event_id;
  out.report.cancelled = head.info_type == "取消";
  out.report.correction = head.info_type == "訂正";
  if (auto epoch = parseIso8601ToEpoch(origin_iso))
    out.report.time_display = jstDisplay(*epoch, true);
  // Coordinate "+35.6+140.1-40000/" (Python line 6131): depth is
  // metres, negative down.
  std::optional<double> lat, lon, depth;
  if (!coordinate.empty()) {
    const char* p = coordinate.c_str();
    char* endp = nullptr;
    double v1 = std::strtod(p, &endp);
    if (endp != p) {
      p = endp;
      double v2 = std::strtod(p, &endp);
      if (endp != p) {
        lat = v1;
        lon = v2;
        p = endp;
        double v3 = std::strtod(p, &endp);
        if (endp != p && v3 != 0) depth = std::abs(v3) / 1000.0;
      }
    }
  }
  fillEqMagnitudeDepthCoords(out.report, magnitude, depth, lat, lon);
  out.report.cross = eqIdentity(out.report, xml_ep_code);
  return out;
}

std::optional<ParsedTsunami> parseVtsegTsunami(std::string_view xml) {
  // VTSE41: Body/Tsunami/Forecast/Item with Kind Name (grade),
  // Areas/Area Name+Code, Status, FirstHeight, MaxHeight.  The
  // grade comes from the Kind Name text; no kind-code mapping is
  // guessed.  Items whose Status is 解除 are lifted areas and are
  // not active areas; a telegram of only lifted items is a
  // cancellation.
  ParsedTsunami out;
  HeadFields head;
  struct Item {
    std::string kind_name;
    std::string status;
    std::string height;
    std::string arrival;
    std::vector<std::pair<std::string, int>> areas;
  };
  std::vector<Item> items;
  std::string area_name;
  int area_code = 0;
  bool saw_tsunami = false;
  SaxCollector collector;
  collector.on_start = [&](const std::vector<std::string>& path,
                           const XmlSax::Attrs&) {
    if (pathEnds(path, {"Forecast", "Item"})) items.push_back(Item{});
    if (pathEnds(path, {"Areas", "Area"})) {
      area_name.clear();
      area_code = 0;
    }
    if (path.back() == "Tsunami") saw_tsunami = true;
  };
  collector.on_end = [&](const std::vector<std::string>& path,
                         const XmlSax::Attrs&, const std::string& text) {
    if (captureHead(path, text, head)) return;
    if (items.empty()) return;
    Item& item = items.back();
    if (pathEnds(path, {"Kind", "Name"})) item.kind_name = trim(text);
    else if (pathEnds(path, {"Item", "Status"})) item.status = trim(text);
    else if (pathEnds(path, {"MaxHeight", "TsunamiHeight"}))
      item.height = trim(text);
    else if (pathEnds(path, {"FirstHeight", "ArrivalTime"})) {
      if (auto epoch = parseIso8601ToEpoch(trim(text)))
        item.arrival = formatJst(*epoch, false);
    } else if (pathEnds(path, {"FirstHeight", "Condition"})) {
      if (text.find("ただちに") != std::string::npos)
        item.arrival = "immediate";
    } else if (pathEnds(path, {"Area", "Name"}))
      area_name = trim(text);
    else if (pathEnds(path, {"Area", "Code"})) {
      if (auto v = parseIntText(text)) area_code = *v;
    } else if (pathEnds(path, {"Areas", "Area"})) {
      if (!area_name.empty() && item.areas.size() < 128)
        item.areas.emplace_back(area_name, area_code);
    }
  };
  if (!collector.run(xml) || !saw_tsunami) return std::nullopt;
  out.event_id = head.event_id;
  fillReportDisplay(head.report_date_time, out.issue_display,
                    out.issue_display);
  // fillReportDisplay wrote HH:MM into the same field; redo cleanly.
  {
    std::string hhmm;
    out.issue_display.clear();
    fillReportDisplay(head.report_date_time, out.issue_display, hhmm);
  }
  auto grade_for = [](const std::string& kind) -> std::string {
    if (kind.find("大津波警報") != std::string::npos) return "MajorWarning";
    if (kind.find("津波警報") != std::string::npos) return "Warning";
    if (kind.find("津波注意報") != std::string::npos) return "Advisory";
    if (kind.find("津波予報") != std::string::npos) return "Watch";
    return "";
  };
  bool any_lifted = false;
  for (const Item& item : items) {
    if (item.status == "解除") {
      any_lifted = true;
      continue;
    }
    std::string grade = grade_for(item.kind_name);
    if (grade.empty()) continue;
    for (const auto& area : item.areas) {
      if (out.areas.size() >= 128) break;
      TsunamiArea a;
      a.name_jp = area.first;
      a.grade = grade;
      a.height = item.height;
      if (item.arrival == "immediate") a.immediate = true;
      else a.arrival = item.arrival;
      out.areas.push_back(std::move(a));
      out.area_codes.push_back(area.second);
    }
  }
  out.cancelled = head.info_type == "取消" ||
                  (out.areas.empty() && any_lifted);
  out.is_test =
      !head.control_status.empty() && head.control_status != "通常";
  return out;
}

std::optional<std::vector<TsunamiObservation>> parseVtsegObservation(
    std::string_view xml) {
  // VTSE51/52: Body/Tsunami/Observation/Item (Area/Station Name,
  // FirstHeight ArrivalTime/Condition, MaxHeight TsunamiHeight).
  // Offshore items may nest Station under Area; the last Name seen
  // in an item is the most specific, so it wins.
  HeadFields head;
  struct Item {
    std::string name;
    std::string height;
    std::string arrival;
  };
  std::vector<Item> items;
  bool saw_tsunami = false;
  SaxCollector collector;
  collector.on_start = [&](const std::vector<std::string>& path,
                           const XmlSax::Attrs&) {
    if (pathEnds(path, {"Observation", "Item"})) items.push_back(Item{});
    if (path.back() == "Tsunami") saw_tsunami = true;
  };
  collector.on_end = [&](const std::vector<std::string>& path,
                         const XmlSax::Attrs&, const std::string& text) {
    if (captureHead(path, text, head)) return;
    if (items.empty()) return;
    Item& item = items.back();
    if (pathEnds(path, {"MaxHeight", "TsunamiHeight"}))
      item.height = trim(text);
    else if (pathEnds(path, {"FirstHeight", "ArrivalTime"})) {
      if (auto epoch = parseIso8601ToEpoch(trim(text)))
        item.arrival = formatJst(*epoch, false);
    } else if (pathEnds(path, {"FirstHeight", "Condition"}))
      item.arrival = trim(text);
    else if (path.back() == "Name" &&
             (pathHas(path, "Station") || pathHas(path, "Area")))
      item.name = trim(text);
  };
  if (!collector.run(xml) || !saw_tsunami) return std::nullopt;
  bool is_test =
      !head.control_status.empty() && head.control_status != "通常";
  std::vector<TsunamiObservation> out;
  for (const Item& item : items) {
    if (item.name.empty() || out.size() >= 128) continue;
    TsunamiObservation obs;
    obs.name_jp = item.name;
    obs.height = item.height;
    obs.arrival = item.arrival;
    obs.is_test = is_test;
    out.push_back(std::move(obs));
  }
  return out;
}

namespace {

int volcanoLevelForKindCode(int code) {
  // _VOLCANO_CODE_TO_LEVEL (line 556).
  switch (code) {
    case 11: case 45: return 1;
    case 12: case 44: return 2;
    case 13: case 42: case 43: return 3;
    case 14: case 47: return 4;
    case 15: case 41: case 46: return 5;
    default: return 0;
  }
}

std::string volcanoWarningTypeFromTitle(const std::string& title) {
  // _extract_volcano_warning_type (line 4505).
  std::size_t pos = title.find("噴火警報（");
  if (pos != std::string::npos) {
    std::size_t end = title.find("）", pos);
    if (end != std::string::npos)
      return title.substr(pos, end - pos + 3);
  }
  for (const char* type :
       {"噴火警報", "噴火予報", "噴火速報", "火山の状況に関する解説情報"})
    if (title.find(type) != std::string::npos) return type;
  return "";
}

}  // namespace

std::optional<ParsedVolcano> parseVfvo50(std::string_view xml) {
  // VFVO50 (_handle_volcano_info, line 4539): the
  // VolcanoInfo[@type='噴火警報・予報（対象火山）'] item.
  ParsedVolcano out;
  HeadFields head;
  bool in_target = false;
  bool saw_target = false;
  SaxCollector collector;
  collector.on_start = [&](const std::vector<std::string>& path,
                           const XmlSax::Attrs& attrs) {
    if (path.back() == "VolcanoInfo") {
      in_target = attrs.type == "噴火警報・予報（対象火山）";
      if (in_target) saw_target = true;
    }
  };
  collector.on_end = [&](const std::vector<std::string>& path,
                         const XmlSax::Attrs&, const std::string& text) {
    if (captureHead(path, text, head)) return;
    if (path.back() == "VolcanoInfo") {
      in_target = false;
      return;
    }
    if (!in_target) return;
    if (pathEnds(path, {"Kind", "Condition"}) && out.condition.empty())
      out.condition = trim(text);
    else if (pathEnds(path, {"Kind", "Code"}) && out.kind_code == 0) {
      if (auto v = parseIntText(text)) out.kind_code = *v;
    } else if (pathEnds(path, {"LastKind", "Code"}) &&
               out.last_kind_code == 0) {
      if (auto v = parseIntText(text)) out.last_kind_code = *v;
    } else if (pathEnds(path, {"Area", "Name"}) &&
               out.volcano_name_jp.empty())
      out.volcano_name_jp = trim(text);
    else if (pathEnds(path, {"Area", "Code"}) && !out.volcano_code) {
      if (auto v = parseIntText(text)) out.volcano_code = v;
    }
  };
  if (!collector.run(xml) || !saw_target || out.volcano_name_jp.empty())
    return std::nullopt;
  out.event_id = head.event_id;
  out.info_type = head.info_type;
  out.is_test =
      !head.control_status.empty() && head.control_status != "通常";
  out.warning_type_jp = volcanoWarningTypeFromTitle(head.title);
  fillReportDisplay(head.report_date_time, out.report_display,
                    out.report_time);
  if (!out.volcano_code)
    out.volcano_code = volcanoCodeForName(out.volcano_name_jp);
  out.level = volcanoLevelForKindCode(out.kind_code);
  out.last_level = volcanoLevelForKindCode(out.last_kind_code);
  if (out.info_type == "取消") out.condition = "解除";
  return out;
}

namespace {

int riverLevelForKindCode(int code, bool& lifted, bool& downgrade) {
  // _RIVER_FLOOD_CODE_TO_LEVEL (line 578).
  lifted = code == 10;
  downgrade = code == 22;
  switch (code) {
    case 10: case 20: case 21: case 22: return 2;
    case 30: case 31: return 3;
    case 40: case 41: return 4;
    case 51: case 53: return 5;
    default: return 0;
  }
}

}  // namespace

std::optional<ParsedRiver> parseVxko(std::string_view xml) {
  // VXKOii (_handle_river_flood_info, line 5018): forecast-area
  // Information gives river name/code + kind code; prefecture
  // Information gives the prefecture names.
  ParsedRiver out;
  HeadFields head;
  std::string information_type;
  bool saw_forecast = false;
  std::string area_name;
  std::string area_code;
  SaxCollector collector;
  collector.on_start = [&](const std::vector<std::string>& path,
                           const XmlSax::Attrs& attrs) {
    if (path.back() == "Information") {
      information_type = attrs.type;
      if (information_type == "指定河川洪水予報（予報区域）")
        saw_forecast = true;
    }
    if (pathEnds(path, {"Areas", "Area"})) {
      area_name.clear();
      area_code.clear();
    }
  };
  collector.on_end = [&](const std::vector<std::string>& path,
                         const XmlSax::Attrs&, const std::string& text) {
    if (captureHead(path, text, head)) return;
    if (path.back() == "Information") {
      information_type.clear();
      return;
    }
    if (information_type == "指定河川洪水予報（予報区域）") {
      if (pathEnds(path, {"Kind", "Code"}) && out.kind_code == 0) {
        if (auto v = parseIntText(text)) out.kind_code = *v;
      } else if (pathEnds(path, {"Area", "Name"}) &&
                 out.river_name_jp.empty())
        out.river_name_jp = trim(text);
      else if (pathEnds(path, {"Area", "Code"}) && out.river_code.empty())
        out.river_code = trim(text);
    } else if (information_type == "指定河川洪水予報（府県予報区等）") {
      if (pathEnds(path, {"Area", "Name"})) area_name = trim(text);
      else if (pathEnds(path, {"Areas", "Area"}) && !area_name.empty() &&
               out.pref_names_jp.size() < 47)
        out.pref_names_jp.push_back(area_name);
    }
  };
  if (!collector.run(xml) || !saw_forecast || out.river_name_jp.empty())
    return std::nullopt;
  out.event_id = head.event_id;
  out.info_type = head.info_type;
  out.is_test =
      !head.control_status.empty() && head.control_status != "通常";
  fillReportDisplay(head.report_date_time, out.report_display,
                    out.report_time);
  bool lifted = false, downgrade = false;
  out.level = riverLevelForKindCode(out.kind_code, lifted, downgrade);
  out.lifted_code = lifted;
  out.downgrade_code = downgrade;
  if (out.info_type == "取消") out.lifted_code = true;
  return out;
}

std::optional<ParsedTyphoon> parseVptw(std::string_view xml) {
  // VPTW60-65 (_fetch_typhoon_info, line 5385): the 実況
  // MeteorologicalInfo; properties dispatched by Type text.
  ParsedTyphoon out;
  HeadFields head;
  bool in_analysis = false;
  bool saw_analysis = false;
  std::string analysis_iso;
  std::string property_type;
  std::string part;  // current *Part element name
  std::string wind_area_type;  // 暴風域 / 強風域 context
  std::string axis_direction;
  SaxCollector collector;
  collector.on_start = [&](const std::vector<std::string>& path,
                           const XmlSax::Attrs& attrs) {
    if (path.back() == "MeteorologicalInfo") {
      in_analysis = false;  // decided by its DateTime type below
    }
    if (pathEnds(path, {"MeteorologicalInfo", "DateTime"}) &&
        attrs.type == "実況") {
      in_analysis = true;
      saw_analysis = true;
    }
    if (path.back().size() > 4 &&
        path.back().compare(path.back().size() - 4, 4, "Part") == 0)
      part = path.back();
    if (attrs.type.find("暴風") != std::string::npos)
      wind_area_type = "storm";
    else if (attrs.type.find("強風") != std::string::npos)
      wind_area_type = "gale";
  };
  collector.on_end = [&](const std::vector<std::string>& path,
                         const XmlSax::Attrs& attrs,
                         const std::string& text) {
    if (captureHead(path, text, head)) return;
    if (path.back() == "MeteorologicalInfo") {
      in_analysis = false;
      return;
    }
    if (!in_analysis) return;
    TyphoonReport& r = out.report;
    if (pathEnds(path, {"MeteorologicalInfo", "DateTime"}))
      analysis_iso = trim(text);
    else if (path.back() == "Type")
      property_type = trim(text);
    else if (pathEnds(path, {"TyphoonNamePart", "Name"}))
      r.name = trim(text);
    else if (pathEnds(path, {"TyphoonNamePart", "Number"}))
      r.number = trim(text);
    else if (pathEnds(path, {"ClassPart", "TyphoonClass"}))
      out.typhoon_class_jp = trim(text);
    else if (pathEnds(path, {"CenterPart", "Coordinate"})) {
      // "+25.0+130.0/" degrees.
      const char* p = text.c_str();
      char* endp = nullptr;
      double v1 = std::strtod(p, &endp);
      if (endp != p) {
        double v2 = std::strtod(endp, &endp);
        r.latitude = v1;
        r.longitude = v2;
      }
    } else if (pathEnds(path, {"CenterPart", "Direction"}))
      r.direction_jp = trim(text);
    else if (pathEnds(path, {"CenterPart", "Speed"})) {
      if (attrs.unit == "km/h" || attrs.unit.empty())
        r.speed_kmh = trim(text);
    } else if (pathEnds(path, {"CenterPart", "Pressure"}))
      r.pressure_hpa = trim(text);
    else if (pathEnds(path, {"WindPart", "WindSpeed"})) {
      // condition 最大風速 / 最大瞬間風速, unit m/s (Python).
      if (attrs.unit == "m/s" || attrs.unit.empty()) {
        if (attrs.condition.find("瞬間") != std::string::npos)
          r.gust_ms = trim(text);
        else if (attrs.condition.find("最大風速") != std::string::npos)
          r.max_wind_ms = trim(text);
      }
    } else if (path.back() == "Direction" &&
               pathHas(path, "Axis"))
      axis_direction = trim(text);
    else if (pathEnds(path, {"Axis", "Radius"}) &&
             (attrs.unit == "km" || attrs.unit.empty())) {
      auto radius = parseIntText(text);
      if (radius && wind_area_type == "storm" &&
          !axis_direction.empty() && r.storm_axes.size() < 4)
        r.storm_axes.emplace_back(axis_direction, *radius);
      else if (radius && wind_area_type == "gale" &&
               !axis_direction.empty() && r.gale_axes.size() < 4)
        r.gale_axes.emplace_back(axis_direction, *radius);
      axis_direction.clear();
    }
    (void)property_type;
    (void)part;
  };
  if (!collector.run(xml) || !saw_analysis || out.report.number.empty())
    return std::nullopt;
  out.is_test =
      !head.control_status.empty() && head.control_status != "通常";
  if (auto epoch = parseIso8601ToEpoch(analysis_iso)) {
    out.analysis_epoch = epoch;
    out.analysis_display = jstDisplay(*epoch, false);
    out.report.update_display = out.analysis_display;
  }
  return out;
}

// ---- trackers ---------------------------------------------------------------

namespace {

CrossIdentity tsunamiIdentity(const ParsedTsunami& parsed,
                              const std::vector<std::pair<
                                  std::string, std::pair<std::string, int>>>&
                                  prev_grades) {
  CrossIdentity id;
  if (parsed.cancelled) {
    id.clear_subjects = true;
    id.add("tsunami", "state", "lifted");
    return id;
  }
  std::vector<std::string> present;
  for (std::size_t i = 0; i < parsed.areas.size(); ++i) {
    const TsunamiArea& area = parsed.areas[i];
    int code = i < parsed.area_codes.size() ? parsed.area_codes[i] : 0;
    int rank = gradeRank(area.grade);
    std::string facet = tsunamiFacetName(area.name_jp, code);
    id.add("tsunami", facet,
           rank > 0 ? "g" + std::to_string(rank)
                    : "g?" + hashHex(area.grade));
    present.push_back(area.name_jp);
  }
  for (const auto& prev : prev_grades) {
    if (std::find(present.begin(), present.end(), prev.first) ==
        present.end())
      id.add("tsunami", tsunamiFacetName(prev.first, prev.second.second),
             "g0");
  }
  return id;
}

CrossIdentity volcanoIdentity(const ParsedVolcano& parsed, int level) {
  CrossIdentity id;
  std::string subject =
      volcanoSubject(parsed.volcano_code, parsed.volcano_name_jp);
  id.add(subject, "level", std::to_string(level));
  if (parsed.condition == "切替") id.force_emit = true;
  return id;
}

std::string riverPrefJp(const ParsedRiver& parsed) {
  return parsed.pref_names_jp.empty() ? "" : parsed.pref_names_jp.front();
}

CrossIdentity riverIdentity(const ParsedRiver& parsed, int level) {
  CrossIdentity id;
  std::optional<int64_t> code;
  if (allDigitsSafe(parsed.river_code))
    code = std::strtoll(parsed.river_code.c_str(), nullptr, 10);
  std::string subject =
      riverSubject(code, parsed.river_name_jp, riverPrefJp(parsed));
  id.add(subject, "level", std::to_string(level));
  return id;
}

std::string typhoonClassFacet(const std::string& typhoon_class_jp) {
  if (typhoon_class_jp.find("温帯低気圧") != std::string::npos)
    return "extratropical";
  if (typhoon_class_jp.find("熱帯低気圧") != std::string::npos)
    return "td";
  if (typhoon_class_jp.find("台風") != std::string::npos) return "typhoon";
  return "class" + hashHex(typhoon_class_jp);
}

CrossIdentity typhoonIdentity(const ParsedTyphoon& parsed) {
  CrossIdentity id;
  auto number = parseIntText(parsed.report.number);
  if (!number || *number <= 0) return id;
  std::string subject = "typhoon|no" + std::to_string(*number);
  if (parsed.analysis_epoch)
    id.add(subject, "analysis",
           utcMinuteKeyFromEpoch(*parsed.analysis_epoch) + "|dt1");
  // Class facet only off the typhoon state (see cross_key.cpp):
  // extratropical/TD transitions change it, a plain typhoon
  // report carries the analysis facet alone.
  std::string cls = typhoonClassFacet(parsed.typhoon_class_jp);
  if (cls != "typhoon") id.add(subject, "class", cls);
  return id;
}

std::string typhoonFingerprint(const ParsedTyphoon& parsed) {
  const TyphoonReport& r = parsed.report;
  auto num = [](const std::optional<double>& v) {
    if (!v) return std::string("-");
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.3f", *v);
    return std::string(buf);
  };
  return r.number + "|" + r.name + "|" + parsed.typhoon_class_jp + "|" +
         num(r.latitude) + "|" + num(r.longitude) + "|" +
         r.pressure_hpa + "|" + r.direction_jp + "|" +
         r.speed_kmh + "|" + r.max_wind_ms + "|" + r.gust_ms +
         "|" + std::to_string(r.storm_axes.size()) + "|" +
         std::to_string(r.gale_axes.size()) + "|" +
         (parsed.analysis_epoch ? std::to_string(*parsed.analysis_epoch)
                                : "-");
}

}  // namespace

std::optional<TsunamiTracker::Outcome> TsunamiTracker::apply(
    const ParsedTsunami& parsed, int64_t now_epoch,
    std::optional<bool> jma_still_active) {
  if (parsed.cancelled) {
    if (grades_.empty()) return std::nullopt;
    int64_t elapsed = now_epoch - issue_epoch_;
    // Python cancel suppression (line 1584): too-soon cancels and
    // cancels contradicted by the JMA cross-check are not sent and
    // the active state is kept.
    if (elapsed < 90) return std::nullopt;
    if (jma_still_active && *jma_still_active) return std::nullopt;
    if (!jma_still_active && elapsed < 300) return std::nullopt;
    Outcome outcome;
    outcome.report.cancelled = true;
    for (const auto& g : grades_)
      outcome.report.prev_grades.emplace_back(g.first, g.second.first);
    outcome.report.now_display = jstDisplay(now_epoch, false);
    outcome.report.hypocenter_name_jp = parsed.hypocenter_name_jp;
    outcome.report.magnitude = parsed.magnitude;
    outcome.report.cross = tsunamiIdentity(parsed, grades_);
    grades_.clear();
    last_event_id_.clear();
    last_fingerprint_.clear();
    return outcome;
  }
  if (parsed.areas.empty()) return std::nullopt;
  std::vector<std::string> pairs;
  for (const TsunamiArea& area : parsed.areas)
    pairs.push_back(area.name_jp + "=" + area.grade);
  std::sort(pairs.begin(), pairs.end());
  std::string fingerprint;
  for (const std::string& pair : pairs) fingerprint += pair + ";";
  {
    // Repeat of the current grade map: nothing new.  (Python
    // dedups on (event_id, grade-map hash) history; comparing
    // against current state instead lets a downgrade back to an
    // earlier map through when an intervening change -- network
    // or satellite via noteExternal -- moved the state away.)
    std::vector<std::string> current;
    for (const auto& g : grades_)
      current.push_back(g.first + "=" + g.second.first);
    std::sort(current.begin(), current.end());
    std::string current_fingerprint;
    for (const std::string& pair : current) current_fingerprint += pair + ";";
    if (fingerprint == current_fingerprint) return std::nullopt;
  }
  Outcome outcome;
  outcome.report.areas = parsed.areas;
  for (const auto& g : grades_)
    outcome.report.prev_grades.emplace_back(g.first, g.second.first);
  outcome.report.now_display = parsed.issue_display.empty()
                                   ? jstDisplay(now_epoch, false)
                                   : parsed.issue_display;
  outcome.report.hypocenter_name_jp = parsed.hypocenter_name_jp;
  outcome.report.magnitude = parsed.magnitude;
  outcome.report.cross = tsunamiIdentity(parsed, grades_);
  if (grades_.empty()) issue_epoch_ = now_epoch;
  grades_.clear();
  for (std::size_t i = 0; i < parsed.areas.size(); ++i) {
    int code = i < parsed.area_codes.size() ? parsed.area_codes[i] : 0;
    grades_.push_back({parsed.areas[i].name_jp,
                       {parsed.areas[i].grade, code}});
  }
  last_event_id_ = parsed.event_id;
  last_fingerprint_ = fingerprint;
  return outcome;
}

void TsunamiTracker::seed(const ParsedTsunami& parsed, int64_t now_epoch) {
  if (parsed.cancelled || parsed.areas.empty()) return;
  grades_.clear();
  for (std::size_t i = 0; i < parsed.areas.size(); ++i) {
    int code = i < parsed.area_codes.size() ? parsed.area_codes[i] : 0;
    grades_.push_back({parsed.areas[i].name_jp,
                       {parsed.areas[i].grade, code}});
  }
  issue_epoch_ = now_epoch;
  last_event_id_ = parsed.event_id;
  std::vector<std::string> pairs;
  for (const TsunamiArea& area : parsed.areas)
    pairs.push_back(area.name_jp + "=" + area.grade);
  std::sort(pairs.begin(), pairs.end());
  last_fingerprint_.clear();
  for (const std::string& pair : pairs) last_fingerprint_ += pair + ";";
}

std::vector<ParsedVolcano> parseVolcanoWarningJson(
    std::string_view json) {
  std::vector<ParsedVolcano> out;
  detail::Json root;
  if (!detail::parseJson(std::string(json), root) ||
      root.type != detail::Json::Type::kArray)
    return out;
  for (const auto& entry : root.array) {
    const detail::Json* infos = entry.find("volcanoInfos");
    if (!infos || infos->type != detail::Json::Type::kArray) continue;
    std::string report_dt;
    if (const detail::Json* dt = entry.find("reportDatetime");
        dt && dt->isString())
      report_dt = dt->str;
    std::string event_id;
    if (const detail::Json* ev = entry.find("eventId");
        ev && ev->isString())
      event_id = ev->str;
    for (const auto& info : infos->array) {
      const detail::Json* type = info.find("type");
      // Only the target-volcano block; municipality blocks repeat
      // the same warning per town.
      if (!type || !type->isString() ||
          type->str.find("対象火山") == std::string::npos)
        continue;
      const detail::Json* items = info.find("items");
      if (!items || items->type != detail::Json::Type::kArray)
        continue;
      for (const auto& item : items->array) {
        const detail::Json* code_j = item.find("code");
        const detail::Json* areas = item.find("areas");
        if (!code_j || !code_j->isString() || !areas ||
            areas->type != detail::Json::Type::kArray)
          continue;
        const int kind_code = std::atoi(code_j->str.c_str());
        const int level = volcanoLevelForKindCode(kind_code);
        if (level < 2) continue;  // incl. unknown island codes
        for (const auto& area : areas->array) {
          const detail::Json* name = area.find("name");
          if (!name || !name->isString() || name->str.empty())
            continue;
          ParsedVolcano parsed;
          parsed.volcano_name_jp = name->str;
          if (const detail::Json* ac = area.find("code");
              ac && ac->isString() && !ac->str.empty())
            parsed.volcano_code = std::atoi(ac->str.c_str());
          parsed.kind_code = kind_code;
          if (const detail::Json* last = item.find("lastCode");
              last && last->isString()) {
            parsed.last_kind_code = std::atoi(last->str.c_str());
            parsed.last_level =
                volcanoLevelForKindCode(parsed.last_kind_code);
          }
          parsed.level = level;
          if (const detail::Json* cond = item.find("condition");
              cond && cond->isString())
            parsed.condition = cond->str;
          if (const detail::Json* nm = item.find("name");
              nm && nm->isString())
            parsed.warning_type_jp = nm->str;
          parsed.event_id = event_id;
          // "2026-09-01T16:00:00+09:00" -> display + HH:MM (JST
          // as received; no timezone conversion).
          if (report_dt.size() >= 16) {
            parsed.report_display =
                report_dt.substr(0, 4) + "/" + report_dt.substr(5, 2) +
                "/" + report_dt.substr(8, 2) + " " +
                report_dt.substr(11, 5);
            parsed.report_time = report_dt.substr(11, 5);
          }
          out.push_back(std::move(parsed));
          if (out.size() >= 128) return out;
        }
      }
    }
  }
  return out;
}

namespace {

template <typename State>
State* findState(std::vector<State>& states, const std::string& key) {
  for (State& state : states)
    if (state.key == key) return &state;
  return nullptr;
}

}  // namespace

std::optional<VolcanoTracker::Outcome> VolcanoTracker::apply(
    const ParsedVolcano& parsed, int64_t now_epoch) {
  const std::string& key = parsed.volcano_name_jp;
  State* state = findState(state_, key);
  int prev_level = state ? state->level : 0;
  std::string prev_issued = state ? state->issued_time : "";
  int old_level = parsed.last_level > 0 ? parsed.last_level : prev_level;

  if (parsed.level == 0 && parsed.condition != "解除")
    return std::nullopt;  // unknown kind code: never guess a level
  if (parsed.condition == "解除" || parsed.level <= 1) {
    // Lift (Python: condition 解除; a level-1 report after a
    // warning is the same state change).  Sendable when the old
    // level was >= 2, from state or from LastKind.
    Outcome outcome;
    if (old_level >= 2) {
      VolcanoLifted lifted;
      lifted.volcano_name_jp = parsed.volcano_name_jp;
      lifted.items.push_back(
          VolcanoLifted::Item{old_level, 1, prev_issued});
      lifted.cross = volcanoIdentity(parsed, 1);
      outcome.lifted = std::move(lifted);
    }
    if (state) {
      state->level = 1;
      state->condition = parsed.condition;
      state->warning_type_jp = parsed.warning_type_jp;
      state->updated_epoch = now_epoch;
      state->sent_snapshot_valid = false;
    } else if (state_.size() < 128) {
      State fresh;
      fresh.key = key;
      fresh.level = 1;
      fresh.condition = parsed.condition;
      fresh.warning_type_jp = parsed.warning_type_jp;
      fresh.updated_epoch = now_epoch;
      state_.push_back(std::move(fresh));
    }
    if (!outcome.lifted) return std::nullopt;
    return outcome;
  }

  bool snapshot_same = state && state->sent_snapshot_valid &&
                       state->sent_level == parsed.level &&
                       state->sent_condition == parsed.condition &&
                       state->sent_warning_type == parsed.warning_type_jp;
  std::string issued_time =
      (prev_level == 0 || parsed.condition != "継続" ||
       prev_issued.empty())
          ? parsed.report_time
          : prev_issued;
  if (!state) {
    if (state_.size() >= 128) return std::nullopt;
    state_.push_back(State{});
    state = &state_.back();
    state->key = key;
  }
  state->level = parsed.level;
  state->condition = parsed.condition;
  state->warning_type_jp = parsed.warning_type_jp;
  state->issued_time = issued_time;
  state->updated_epoch = now_epoch;
  if (snapshot_same) return std::nullopt;

  Outcome outcome;
  VolcanoReport report;
  report.volcano_name_jp = parsed.volcano_name_jp;
  report.level = parsed.level;
  report.old_level = old_level;
  report.condition = parsed.condition == "引上げ"
                         ? VolcanoReport::Condition::kRaise
                         : parsed.condition == "引下げ"
                               ? VolcanoReport::Condition::kLower
                               : parsed.condition == "切替"
                                     ? VolcanoReport::Condition::kSwitch
                                     : VolcanoReport::Condition::kContinue;
  report.warning_type_jp = parsed.warning_type_jp;
  report.issued_time = issued_time;
  report.cross = volcanoIdentity(parsed, parsed.level);
  outcome.report = std::move(report);
  if (parsed.condition == "引下げ" && old_level >= 2) {
    VolcanoLifted lifted;
    lifted.volcano_name_jp = parsed.volcano_name_jp;
    lifted.items.push_back(
        VolcanoLifted::Item{old_level, parsed.level, prev_issued});
    lifted.cross = volcanoIdentity(parsed, parsed.level);
    outcome.lifted = std::move(lifted);
  }
  state->sent_snapshot_valid = true;
  state->sent_level = parsed.level;
  state->sent_condition = parsed.condition;
  state->sent_warning_type = parsed.warning_type_jp;
  return outcome;
}

void VolcanoTracker::seed(const ParsedVolcano& parsed, int64_t now_epoch) {
  State* state = findState(state_, parsed.volcano_name_jp);
  if (!state) {
    if (state_.size() >= 128) return;
    state_.push_back(State{});
    state = &state_.back();
    state->key = parsed.volcano_name_jp;
  }
  state->level = parsed.level > 0 ? parsed.level : 1;
  state->condition = parsed.condition;
  state->warning_type_jp = parsed.warning_type_jp;
  state->issued_time = parsed.report_time;
  state->updated_epoch = now_epoch;
  state->sent_snapshot_valid = parsed.level >= 2;
  state->sent_level = parsed.level;
  state->sent_condition = parsed.condition;
  state->sent_warning_type = parsed.warning_type_jp;
}

std::optional<RiverTracker::Outcome> RiverTracker::apply(
    const ParsedRiver& parsed, int64_t now_epoch) {
  std::string key = parsed.river_name_jp + "|" + parsed.river_code;
  State* state = findState(state_, key);
  int prev_level = state ? state->level : 0;
  std::string prev_issued = state ? state->issued_time : "";
  std::string pref_jp = riverPrefJp(parsed);
  if (pref_jp.empty() && state) pref_jp = state->pref_jp;

  auto store = [&](int level, const std::string& issued) {
    if (!state) {
      if (state_.size() >= 512) return;
      state_.push_back(State{});
      state = &state_.back();
      state->key = key;
      state->river_name_jp = parsed.river_name_jp;
      state->river_code = parsed.river_code;
    }
    state->level = level;
    state->pref_jp = pref_jp;
    state->issued_time = issued;
    state->updated_epoch = now_epoch;
  };

  if (parsed.lifted_code || parsed.downgrade_code) {
    int new_level = parsed.downgrade_code ? 2 : 1;
    Outcome outcome;
    if (prev_level >= 3) {
      RiverLifted lifted;
      lifted.river_name_jp = parsed.river_name_jp;
      lifted.pref_jp = pref_jp;
      lifted.old_level = prev_level;
      lifted.new_level = new_level;
      lifted.issued_time = prev_issued;
      lifted.cross = riverIdentity(parsed, new_level);
      outcome.lifted = std::move(lifted);
    }
    store(new_level, prev_issued);
    if (state) state->sent_snapshot_valid = false;
    if (!outcome.lifted) return std::nullopt;
    return outcome;
  }
  if (parsed.level <= 0) return std::nullopt;
  if (parsed.level < 3) {
    // Downgrade below the sendable band without a lifted code:
    // still a downgrade notice when the previous level was >= 3
    // (requirement: downgrades are transmitted).
    Outcome outcome;
    if (prev_level >= 3) {
      RiverLifted lifted;
      lifted.river_name_jp = parsed.river_name_jp;
      lifted.pref_jp = pref_jp;
      lifted.old_level = prev_level;
      lifted.new_level = parsed.level;
      lifted.issued_time = prev_issued;
      lifted.cross = riverIdentity(parsed, parsed.level);
      outcome.lifted = std::move(lifted);
    }
    store(parsed.level, prev_issued);
    if (state) state->sent_snapshot_valid = false;
    if (!outcome.lifted) return std::nullopt;
    return outcome;
  }
  bool snapshot_same = state && state->sent_snapshot_valid &&
                       state->sent_level == parsed.level;
  std::string issued_time = (prev_level == 0 || prev_level != parsed.level ||
                             prev_issued.empty())
                                ? parsed.report_time
                                : prev_issued;
  store(parsed.level, issued_time);
  if (snapshot_same) return std::nullopt;
  Outcome outcome;
  RiverReport report;
  report.river_name_jp = parsed.river_name_jp;
  report.pref_jp = pref_jp;
  report.level = parsed.level;
  report.old_level = prev_level;
  report.issued_time = issued_time;
  report.cross = riverIdentity(parsed, parsed.level);
  outcome.report = std::move(report);
  if (state) {
    state->sent_snapshot_valid = true;
    state->sent_level = parsed.level;
  }
  return outcome;
}

void RiverTracker::seed(const ParsedRiver& parsed, int64_t now_epoch) {
  std::string key = parsed.river_name_jp + "|" + parsed.river_code;
  State* state = findState(state_, key);
  if (!state) {
    if (state_.size() >= 512) return;
    state_.push_back(State{});
    state = &state_.back();
    state->key = key;
    state->river_name_jp = parsed.river_name_jp;
    state->river_code = parsed.river_code;
  }
  state->level = parsed.lifted_code ? 1 : parsed.level;
  state->pref_jp = riverPrefJp(parsed);
  state->issued_time = parsed.report_time;
  state->updated_epoch = now_epoch;
  state->sent_snapshot_valid = parsed.level >= 3 && !parsed.lifted_code;
  state->sent_level = parsed.level;
}

std::vector<TyphoonReport> TyphoonTracker::apply(
    const std::vector<ParsedTyphoon>& batch, int64_t now_epoch) {
  std::vector<TyphoonReport> out;
  for (const ParsedTyphoon& parsed : batch) {
    State* state = nullptr;
    for (State& s : state_)
      if (s.number == parsed.report.number) state = &s;
    std::string fingerprint = typhoonFingerprint(parsed);
    TyphoonReport::Transition transition = TyphoonReport::Transition::kNone;
    if (!state) {
      if (state_.size() >= 32) continue;
      state_.push_back(State{});
      state = &state_.back();
      state->number = parsed.report.number;
      transition = TyphoonReport::Transition::kNewBirth;
    } else {
      std::string prev_class = state->typhoon_class_jp;
      std::string now_class = parsed.typhoon_class_jp;
      bool was_typhoon = prev_class.find("台風") != std::string::npos;
      bool now_extratropical =
          now_class.find("温帯低気圧") != std::string::npos;
      bool now_td = now_class.find("熱帯低気圧") != std::string::npos;
      bool now_typhoon = now_class.find("台風") != std::string::npos;
      if (state->dissipated && now_typhoon)
        transition = TyphoonReport::Transition::kRebirth;
      else if (was_typhoon && now_extratropical)
        transition = TyphoonReport::Transition::kExtratropical;
      else if (was_typhoon && now_td)
        transition = TyphoonReport::Transition::kTropicalDepression;
    }
    bool changed = fingerprint != state->summary_fingerprint;
    state->name = parsed.report.name;
    state->typhoon_class_jp = parsed.typhoon_class_jp;
    state->summary_fingerprint = fingerprint;
    state->last_seen_epoch = now_epoch;
    state->dissipated = false;
    state->last_report = parsed.report;
    if (!changed && transition == TyphoonReport::Transition::kNone) continue;
    TyphoonReport report = parsed.report;
    report.transition = transition;
    if (transition != TyphoonReport::Transition::kNone)
      report.transition_since = jstDisplay(now_epoch, false);
    report.cross = typhoonIdentity(parsed);
    // Force only transitions whose information the analysis facet
    // cannot express; birth/rebirth carry a new analysis facet,
    // and forcing them would defeat suppression when the
    // satellite copy arrived first.
    if (transition == TyphoonReport::Transition::kExtratropical ||
        transition == TyphoonReport::Transition::kTropicalDepression)
      report.cross.force_emit = true;
    out.push_back(std::move(report));
  }
  return out;
}

std::vector<TyphoonReport> TyphoonTracker::checkDissipated(
    int64_t now_epoch) {
  std::vector<TyphoonReport> out;
  for (State& state : state_) {
    if (state.dissipated) continue;
    if (now_epoch - state.last_seen_epoch < 6 * 3600) continue;
    bool was_typhoon =
        state.typhoon_class_jp.find("台風") != std::string::npos;
    state.dissipated = true;
    state.dissipated_epoch = now_epoch;
    if (!was_typhoon) continue;  // already extratropical/TD (Python)
    TyphoonReport report;
    report.number = state.number;
    report.name = state.name;
    report.transition = TyphoonReport::Transition::kDissipated;
    report.transition_since = jstDisplay(now_epoch, false);
    report.update_display = jstDisplay(now_epoch, false);
    if (auto number = parseIntText(state.number); number && *number > 0) {
      report.cross.add("typhoon|no" + std::to_string(*number), "class",
                       "dissipated");
    }
    out.push_back(std::move(report));
  }
  return out;
}

void TyphoonTracker::seed(const std::vector<ParsedTyphoon>& batch,
                          int64_t now_epoch) {
  for (const ParsedTyphoon& parsed : batch) {
    State* state = nullptr;
    for (State& s : state_)
      if (s.number == parsed.report.number) state = &s;
    if (!state) {
      if (state_.size() >= 32) continue;
      state_.push_back(State{});
      state = &state_.back();
      state->number = parsed.report.number;
    }
    state->name = parsed.report.name;
    state->typhoon_class_jp = parsed.typhoon_class_jp;
    state->summary_fingerprint = typhoonFingerprint(parsed);
    state->last_seen_epoch = now_epoch;
    state->dissipated = false;
    state->last_report = parsed.report;
  }
}


void TsunamiTracker::noteExternal(const std::string& area_name_jp,
                                  const std::string& grade,
                                  int region_code) {
  for (auto& g : grades_) {
    if (g.first == area_name_jp) {
      g.second.first = grade;
      if (region_code > 0) g.second.second = region_code;
      return;
    }
  }
  if (grades_.size() < 128)
    grades_.push_back({area_name_jp, {grade, region_code}});
}

void TsunamiTracker::noteExternalCancel() {
  grades_.clear();
  last_event_id_.clear();
  last_fingerprint_.clear();
}

void VolcanoTracker::noteExternal(const std::string& volcano_name_jp,
                                  int level, int64_t now_epoch) {
  State* state = findState(state_, volcano_name_jp);
  if (!state) {
    if (state_.size() >= 128) return;
    state_.push_back(State{});
    state = &state_.back();
    state->key = volcano_name_jp;
  }
  state->level = level;
  state->updated_epoch = now_epoch;
  state->sent_snapshot_valid = false;
}

void RiverTracker::noteExternal(const std::string& river_name_jp,
                                const std::string& river_code, int level,
                                int64_t now_epoch) {
  std::string key = river_name_jp + "|" + river_code;
  State* state = findState(state_, key);
  if (!state) {
    if (state_.size() >= 512) return;
    state_.push_back(State{});
    state = &state_.back();
    state->key = key;
    state->river_name_jp = river_name_jp;
    state->river_code = river_code;
  }
  state->level = level;
  state->updated_epoch = now_epoch;
  state->sent_snapshot_valid = false;
}


// ---- weather warning inputs -------------------------------------------
std::optional<R8Result> parseR8Json(std::string_view json,
                                    uint32_t office_code) {
  if (json.size() > JsonScan::kMaxInput) return std::nullopt;
  JsonScan js{json};
  R8Result out;
  // R8 carries one array element per phenomenon family
  // (VPWW55..61), each listing every class10 area but only
  // that family's kinds.  Python _get_all_warnings_r8 sorts
  // elements by reportDatetime and keeps, per (area, kind
  // code), the latest status; active kinds are the union
  // across elements.  Overwriting the whole area per element
  // dropped kinds from other families and produced false
  // LIFTED sends (Shonai storm, 2026-12-18: the VPWW59 wave
  // element erased the VPWW58 storm kind).
  struct KindRecord {
    uint32_t area = 0;
    int code = 0;
    bool active = false;
    int64_t epoch = 0;
    std::size_t seq = 0;
  };
  std::vector<KindRecord> records;
  std::size_t seq = 0;
  bool ok = js.scanArray([&] {
    std::string report_dt;
    std::vector<KindRecord> element_records;
    bool elem_ok = js.scanObject([&](const std::string& key) {
      if (key == "reportDatetime") return js.readScalarText(report_dt);
      if (key == "warning") {
        return js.scanObject([&](const std::string& wkey) {
          if (wkey != "class10Items") return js.skipValue();
          return js.scanArray([&] {
            std::string area_code;
            std::vector<std::pair<int, bool>> kinds;
            bool item_ok = js.scanObject([&](const std::string& ikey) {
              if (ikey == "areaCode")
                return js.readScalarText(area_code);
              if (ikey == "kinds") {
                return js.scanArray([&] {
                  std::string code, status;
                  bool kind_ok = js.scanObject(
                      [&](const std::string& kkey) {
                        if (kkey == "code")
                          return js.readScalarText(code);
                        if (kkey == "status")
                          return js.readScalarText(status);
                        return js.skipValue();
                      });
                  if (!kind_ok) return false;
                  // A codeless 発表警報・注意報はなし entry
                  // clears nothing by itself (Python keys it
                  // under "" and filters it out); only a
                  // coded 解除 lifts that kind.
                  if (auto v = parseIntText(code)) {
                    bool active = status != "解除" &&
                                  status != "発表警報・注意報はなし";
                    kinds.push_back({*v, active});
                  }
                  return true;
                });
              }
              return js.skipValue();
            });
            if (!item_ok) return false;
            auto area = parseIntText(area_code);
            if (area && *area > 0) {
              const char* en = nullptr;
              uint32_t url = 0;
              if (weatherAreaEn(static_cast<uint32_t>(*area), &en,
                                &url) &&
                  url == office_code) {
                for (auto& [code, active] : kinds) {
                  KindRecord rec;
                  rec.area = static_cast<uint32_t>(*area);
                  rec.code = code;
                  rec.active = active;
                  rec.seq = seq++;
                  element_records.push_back(rec);
                }
              }
            }
            return true;
          });
        });
      }
      return js.skipValue();
    });
    if (!elem_ok) return false;
    auto epoch = parseIso8601ToEpoch(trim(report_dt));
    for (auto& rec : element_records) {
      rec.epoch = epoch.value_or(0);
      records.push_back(rec);
    }
    if (epoch && *epoch > out.latest_epoch) out.latest_epoch = *epoch;
    return true;
  });
  if (!ok || !js.atEnd()) return std::nullopt;
  // Latest status per (area, kind): newer reportDatetime
  // wins regardless of array order; ties keep the later
  // element (Python sorts stably by reportDatetime).
  std::vector<KindRecord> best;
  for (const auto& rec : records) {
    bool found = false;
    for (auto& b : best) {
      if (b.area == rec.area && b.code == rec.code) {
        found = true;
        if (rec.epoch > b.epoch ||
            (rec.epoch == b.epoch && rec.seq > b.seq))
          b = rec;
        break;
      }
    }
    if (!found) best.push_back(rec);
  }
  std::sort(best.begin(), best.end(),
            [](const KindRecord& a, const KindRecord& b) {
              if (a.epoch != b.epoch) return a.epoch < b.epoch;
              return a.seq < b.seq;
            });
  for (const auto& rec : best) {
    if (!rec.active) continue;
    AreaObservation* obs = nullptr;
    for (auto& a : out.areas)
      if (a.areaCode == rec.area) obs = &a;
    if (!obs) {
      AreaObservation fresh;
      fresh.areaCode = rec.area;
      out.areas.push_back(std::move(fresh));
      obs = &out.areas.back();
    }
    obs->kindCodes.push_back(rec.code);
    if (rec.epoch > 0 &&
        (!obs->reportEpoch || rec.epoch > *obs->reportEpoch))
      obs->reportEpoch = rec.epoch;
  }
  return out;
}

std::optional<VpwwSnapshot> parseVpww(std::string_view xml,
                                      const std::string& region_code,
                                      const std::string& vpww_code) {
  VpwwSnapshot out;
  out.region_code = region_code;
  out.vpww_code = vpww_code;
  HeadFields head;
  bool in_warning = false;
  // Current Item accumulation.
  bool in_item = false;
  uint32_t item_area = 0;
  bool item_area_known = false;
  std::vector<int> item_kinds;
  std::string kind_code, kind_status;
  bool in_kind = false;
  auto flush_item = [&]() {
    if (!in_item) return;
    if (item_area_known) {
      if (std::find(out.covered.begin(), out.covered.end(),
                    item_area) == out.covered.end())
        out.covered.push_back(item_area);
      bool replaced = false;
      for (auto& a : out.areas)
        if (a.areaCode == item_area) {
          a.kindCodes = item_kinds;
          replaced = true;
        }
      if (!replaced && !item_kinds.empty()) {
        AreaObservation obs;
        obs.areaCode = item_area;
        obs.kindCodes = item_kinds;
        out.areas.push_back(std::move(obs));
      }
    } else if (item_area != 0) {
      if (std::find(out.unknown_areas.begin(), out.unknown_areas.end(),
                    item_area) == out.unknown_areas.end())
        out.unknown_areas.push_back(item_area);
    }
    in_item = false;
    item_area = 0;
    item_area_known = false;
    item_kinds.clear();
  };
  SaxCollector collector;
  collector.on_start = [&](const std::vector<std::string>& path,
                           const XmlSax::Attrs& attrs) {
    if (path.back() == "Warning")
      in_warning = attrs.type == "気象警報・注意報（一次細分区域等）";
    if (in_warning && path.back() == "Item") {
      flush_item();
      in_item = true;
    }
    if (in_item && path.back() == "Kind") {
      in_kind = true;
      kind_code.clear();
      kind_status.clear();
    }
  };
  collector.on_end = [&](const std::vector<std::string>& path,
                         const XmlSax::Attrs&, const std::string& text) {
    if (captureHead(path, text, head)) return;
    if (path.back() == "Warning") {
      flush_item();
      in_warning = false;
      return;
    }
    if (!in_item) return;
    if (pathEnds(path, {"Area", "Code"}) && item_area == 0) {
      if (auto v = parseIntText(text)) {
        item_area = static_cast<uint32_t>(*v);
        const char* en = nullptr;
        item_area_known = weatherAreaEn(item_area, &en, nullptr);
      }
    } else if (in_kind && pathEnds(path, {"Kind", "Code"})) {
      kind_code = trim(text);
    } else if (in_kind && pathEnds(path, {"Kind", "Status"})) {
      kind_status = trim(text);
    } else if (path.back() == "Kind" && in_kind) {
      in_kind = false;
      if (kind_status != "解除" &&
          kind_status != "発表警報・注意報はなし") {
        if (auto v = parseIntText(kind_code)) item_kinds.push_back(*v);
      }
    } else if (path.back() == "Item") {
      flush_item();
    }
  };
  if (!collector.run(xml)) return std::nullopt;
  flush_item();
  auto epoch = parseIso8601ToEpoch(trim(head.report_date_time));
  if (!epoch) return std::nullopt;  // Python: no ReportDateTime -> drop
  out.report_epoch = *epoch;
  out.is_test =
      !head.control_status.empty() && head.control_status != "通常";
  for (auto& a : out.areas) a.reportEpoch = out.report_epoch;
  if (out.region_code.empty() && !out.covered.empty()) {
    uint32_t first = *std::min_element(out.covered.begin(),
                                       out.covered.end());
    uint32_t url = 0;
    if (weatherAreaEn(first, nullptr, &url)) {
      char buf[8];
      std::snprintf(buf, sizeof(buf), "%06u", url);
      out.region_code = buf;
    }
  }
  return out;
}

bool XmlWarningState::addSnapshot(VpwwSnapshot snap) {
  for (auto& existing : snaps_) {
    if (existing.region_code == snap.region_code &&
        existing.vpww_code == snap.vpww_code) {
      if (existing.report_epoch > snap.report_epoch) return false;
      existing = std::move(snap);
      return true;
    }
  }
  if (snaps_.size() >= 512) snaps_.erase(snaps_.begin());
  snaps_.push_back(std::move(snap));
  return true;
}

XmlWarningState::Assembled XmlWarningState::assemble() const {
  auto is_primary = [](const std::string& code) {
    return code >= "VPWW55" && code <= "VPWW61";
  };
  std::vector<std::string> primary_regions;
  for (const auto& s : snaps_)
    if (is_primary(s.vpww_code) &&
        std::find(primary_regions.begin(), primary_regions.end(),
                  s.region_code) == primary_regions.end())
      primary_regions.push_back(s.region_code);
  Assembled out;
  // (area,kind) -> (primary, epoch)
  struct Best { uint32_t area; int kind; bool primary; int64_t epoch; };
  std::vector<Best> best;
  for (const auto& s : snaps_) {
    bool primary = is_primary(s.vpww_code);
    if (!primary &&
        std::find(primary_regions.begin(), primary_regions.end(),
                  s.region_code) != primary_regions.end())
      continue;
    for (uint32_t area : s.covered) {
      if (std::find(out.covered.begin(), out.covered.end(), area) ==
          out.covered.end())
        out.covered.push_back(area);
      bool found = false;
      for (auto& [a, e] : out.area_epoch)
        if (a == area) {
          if (s.report_epoch > e) e = s.report_epoch;
          found = true;
        }
      if (!found) out.area_epoch.push_back({area, s.report_epoch});
    }
    for (const auto& obs : s.areas) {
      for (int kind : obs.kindCodes) {
        bool found = false;
        for (auto& b : best) {
          if (b.area == obs.areaCode && b.kind == kind) {
            found = true;
            if ((primary && !b.primary) ||
                (primary == b.primary && s.report_epoch >= b.epoch)) {
              b.primary = primary;
              b.epoch = s.report_epoch;
            }
          }
        }
        if (!found)
          best.push_back({obs.areaCode, kind, primary, s.report_epoch});
      }
    }
  }
  for (uint32_t area : out.covered) {
    AreaObservation obs;
    obs.areaCode = area;
    int64_t latest = 0;
    for (const auto& b : best)
      if (b.area == area) {
        obs.kindCodes.push_back(b.kind);
        if (b.epoch > latest) latest = b.epoch;
      }
    if (latest > 0) obs.reportEpoch = latest;
    out.areas.push_back(std::move(obs));
  }
  return out;
}


// ---- volcano event telegrams (VFVO52/54/55/56/60) -------------------
std::optional<ParsedVolcanoEvent> parseVolcanoEvent(
    std::string_view xml, const std::string& code) {
  ParsedVolcanoEvent out;
  out.code = code;
  HeadFields head;
  std::string area_name, area_code;
  SaxCollector collector;
  collector.on_start = [&](const std::vector<std::string>& path,
                           const XmlSax::Attrs&) {
    if (pathEnds(path, {"Areas", "Area"})) {
      area_name.clear();
      area_code.clear();
    }
  };
  collector.on_end = [&](const std::vector<std::string>& path,
                         const XmlSax::Attrs&, const std::string& text) {
    if (captureHead(path, text, head)) return;
    if (pathEnds(path, {"Kind", "Name"}) && out.phenomenon_jp.empty())
      out.phenomenon_jp = trim(text);
    else if (pathEnds(path, {"Area", "Name"}))
      area_name = trim(text);
    else if (pathEnds(path, {"Area", "Code"}))
      area_code = trim(text);
    else if (pathEnds(path, {"Areas", "Area"}) &&
             out.volcano_name_jp.empty() && !area_name.empty() &&
             area_code.size() <= 3 &&
             area_code.find_first_not_of("0123456789") ==
                 std::string::npos &&
             !area_code.empty())
      // Volcano codes are <=3 digits; municipality codes are 7.
      out.volcano_name_jp = area_name;
  };
  if (!collector.run(xml)) return std::nullopt;
  if (out.volcano_name_jp.empty()) {
    // Head/Title form: 「火山名 X ...」
    std::size_t pos = head.title.find("火山名");
    if (pos != std::string::npos) {
      std::string rest = trim(head.title.substr(pos + 9));
      std::size_t sp = rest.find_first_of(" \t　");
      out.volcano_name_jp =
          sp == std::string::npos ? rest : rest.substr(0, sp);
    }
  }
  if (out.volcano_name_jp.empty()) return std::nullopt;
  out.is_test =
      !head.control_status.empty() && head.control_status != "通常";
  std::string hhmm;
  fillReportDisplay(head.report_date_time, out.report_display, hhmm);
  return out;
}

std::vector<std::string> volcanoEventLines(
    const ParsedVolcanoEvent& parsed, const std::string& volcano_en,
    const std::string& now_display) {
  std::string when = parsed.report_display.empty()
                         ? now_display
                         : parsed.report_display;
  const char* label = "Volcano report";
  if (parsed.code == "VFVO56") label = "Eruption flash report";
  else if (parsed.code == "VFVO52") label = "Eruption observation report";
  else if (parsed.code == "VFVO54") label = "Ashfall forecast (rapid)";
  else if (parsed.code == "VFVO55") label = "Ashfall forecast (detailed)";
  else if (parsed.code == "VFVO60") label = "Plume direction report";
  const char* phenomenon = nullptr;
  const std::string& ph = parsed.phenomenon_jp;
  if (ph == "爆発") phenomenon = "Explosion";
  else if (ph == "噴火") phenomenon = "Eruption";
  else if (ph == "噴火開始") phenomenon = "Eruption started";
  else if (ph == "連続噴火継続") phenomenon = "Continuous eruption ongoing";
  else if (ph == "連続噴火停止") phenomenon = "Continuous eruption stopped";
  else if (ph == "噴火多発") phenomenon = "Frequent eruptions";
  else if (ph == "爆発したもよう") phenomenon = "Possible explosion";
  else if (ph == "噴火したもよう") phenomenon = "Possible eruption";
  else if (ph == "噴火開始したもよう") phenomenon = "Possible eruption start";
  else if (ph == "連続噴火が継続しているもよう")
    phenomenon = "Possible continuous eruption";
  else if (ph == "連続噴火は停止したもよう")
    phenomenon = "Continuous eruption may have stopped";
  std::string body = "[VOLCANO] <ERUPTION> " + volcano_en + " (" + label;
  if (phenomenon && (parsed.code == "VFVO52" ||
                     parsed.code == "VFVO56") &&
      std::string(label).find(phenomenon) == std::string::npos)
    body += std::string(": ") + phenomenon;
  body += ")";
  return {"[[VOLCANO ERUPTION]] " + when, body};
}

// ---- weather disaster flash (VPBS50) ---------------------------------
std::optional<ParsedVpbs> parseVpbs50(std::string_view xml) {
  ParsedVpbs out;
  HeadFields head;
  std::string headline_text;
  bool in_headline = false;
  SaxCollector collector;
  collector.on_start = [&](const std::vector<std::string>& path,
                           const XmlSax::Attrs&) {
    if (path.back() == "Headline") in_headline = true;
  };
  collector.on_end = [&](const std::vector<std::string>& path,
                         const XmlSax::Attrs&, const std::string& text) {
    if (captureHead(path, text, head)) return;
    if (path.back() == "Headline") {
      in_headline = false;
      return;
    }
    if (in_headline && path.back() == "Text" && headline_text.empty())
      headline_text = trim(text);
    else if (in_headline && pathEnds(path, {"Area", "Code"})) {
      if (auto v = parseIntText(text); v && *v > 0 &&
          out.area_codes.size() < 32 &&
          std::find(out.area_codes.begin(), out.area_codes.end(),
                    static_cast<uint32_t>(*v)) == out.area_codes.end())
        out.area_codes.push_back(static_cast<uint32_t>(*v));
    } else if (path.back() == "Precipitation" && out.precip_mm.empty()) {
      std::string t = trim(text);
      const char* p = t.c_str();
      char* endp = nullptr;
      std::strtod(p, &endp);
      if (endp != p)
        out.precip_mm.assign(p, static_cast<const char*>(endp));
    }
  };
  if (!collector.run(xml)) return std::nullopt;
  std::string haystack = head.title + headline_text;
  if (haystack.find("線状降水帯直前") != std::string::npos)
    out.kind = ParsedVpbs::Kind::kLinearBandForecast;
  else if (haystack.find("線状降水帯") != std::string::npos)
    out.kind = ParsedVpbs::Kind::kLinearBand;
  else if (haystack.find("記録的短時間大雨") != std::string::npos)
    out.kind = ParsedVpbs::Kind::kRecordRain;
  out.is_test =
      !head.control_status.empty() && head.control_status != "通常";
  std::string hhmm;
  fillReportDisplay(head.report_date_time, out.report_display, hhmm);
  return out;
}

std::vector<std::string> vpbsLines(
    const ParsedVpbs& parsed, const std::vector<std::string>& area_ens,
    const std::string& now_display) {
  std::string when =
      parsed.report_display.empty() ? now_display : parsed.report_display;
  std::string header, body;
  switch (parsed.kind) {
    case ParsedVpbs::Kind::kRecordRain:
      header = "[[RECORD RAIN]] " + when;
      body = "[WX] Record-breaking short-duration heavy rain";
      break;
    case ParsedVpbs::Kind::kLinearBand:
      header = "[[LINEAR RAIN BAND]] " + when;
      body = "[WX] Linear rain band occurring";
      break;
    case ParsedVpbs::Kind::kLinearBandForecast:
      header = "[[LINEAR RAIN BAND]] " + when;
      body = "[WX] Linear rain band expected within 3h";
      break;
    case ParsedVpbs::Kind::kOther:
      return {};
  }
  if (!area_ens.empty()) {
    body += " | ";
    std::size_t shown = std::min<std::size_t>(area_ens.size(), 4);
    for (std::size_t i = 0; i < shown; ++i) {
      if (i) body += "/";
      body += area_ens[i];
    }
    if (area_ens.size() > shown)
      body += "+" + std::to_string(area_ens.size() - shown);
  }
  if (parsed.kind == ParsedVpbs::Kind::kRecordRain &&
      !parsed.precip_mm.empty())
    body += " | " + parsed.precip_mm + "mm/h";
  return {header, body};
}

// ---- megaquake (VYSE50/60, eqvol.xml) ----------------------------------
std::optional<ParsedMegaquake> parseMegaquake(std::string_view xml,
                                              bool aftershock) {
  ParsedMegaquake out;
  out.aftershock = aftershock;
  HeadFields head;
  bool in_headline = false;
  SaxCollector collector;
  collector.on_start = [&](const std::vector<std::string>& path,
                           const XmlSax::Attrs&) {
    if (path.back() == "Headline") in_headline = true;
  };
  collector.on_end = [&](const std::vector<std::string>& path,
                         const XmlSax::Attrs&, const std::string& text) {
    if (captureHead(path, text, head)) return;
    if (in_headline && path.back() == "Text" &&
        out.headline_jp.empty())
      out.headline_jp = trim(text);
    if (path.back() == "Headline") in_headline = false;
  };
  if (!collector.run(xml)) return std::nullopt;
  out.is_test =
      !head.control_status.empty() && head.control_status != "通常";
  out.info_type = head.info_type;
  out.lifted = out.info_type == "取消" ||
               out.headline_jp.find("終了") != std::string::npos ||
               out.headline_jp.find("解除") != std::string::npos;
  std::string hhmm;
  fillReportDisplay(head.report_date_time, out.report_display, hhmm);
  if (!aftershock) {
    const std::string& h = out.headline_jp;
    out.unknown_headline =
        h.find("巨大地震警戒") == std::string::npos &&
        h.find("巨大地震注意") == std::string::npos &&
        h.find("調査終了") == std::string::npos &&
        out.info_type != "取消" &&
        h.find("調査") == std::string::npos;
  }
  return out;
}

std::vector<std::string> megaquakeLines(const ParsedMegaquake& parsed,
                                        const std::string& now_display) {
  std::string when = parsed.report_display.empty() ? now_display
                                                   : parsed.report_display;
  if (parsed.aftershock) {
    std::string body =
        parsed.lifted
            ? "[AFTERSHOCK] <ADVISORY LIFTED> HOKKAIDO/SANRIKU "
              "Subsequent Earthquake Advisory\n"
              "https://www.jma.go.jp/bosai/nceq/"
            : "[AFTERSHOCK] <ADVISORY ACTIVE> HOKKAIDO/SANRIKU "
              "Subsequent Earthquake Advisory\n"
              "https://www.jma.go.jp/bosai/nceq/";
    return {"[[MEGAQUAKE INFO]] " + when, body};
  }
  const std::string& h = parsed.headline_jp;
  std::string header, body;
  if (h.find("巨大地震警戒") != std::string::npos) {
    header = "[[MEGAQUAKE WR]] " + when;
    body = "[NANKAI TROUGH] <ALERT> High probability of a great "
           "earthquake.\nhttps://www.jma.go.jp/bosai/nteq/";
  } else if (h.find("巨大地震注意") != std::string::npos) {
    header = "[[MEGAQUAKE WR]] " + when;
    body = "[NANKAI TROUGH] <WARNING> Increased probability of a "
           "great earthquake.\nhttps://www.jma.go.jp/bosai/nteq/";
  } else if (h.find("調査終了") != std::string::npos ||
             parsed.info_type == "取消") {
    header = "[[MEGAQUAKE WR]] " + when;
    body = "[NANKAI TROUGH] <LIFTED> Survey completed. No "
           "significant anomaly detected.\n"
           "https://www.jma.go.jp/bosai/nteq/";
  } else if (h.find("調査") != std::string::npos) {
    header = "[[MEGAQUAKE INFO]] " + when;
    body = "[NANKAI TROUGH] <SURVEYING> Surveying for possible "
           "great earthquake along the Nankai Trough.\n"
           "https://www.jma.go.jp/bosai/nteq/";
  } else {
    header = "[[MEGAQUAKE INFO]] " + when;
    body = "[NANKAI TROUGH] <INFO> Nankai Trough earthquake "
           "information issued.\nhttps://www.jma.go.jp/bosai/nteq/";
  }
  return {header, body};
}

}  // namespace jpeq_lite

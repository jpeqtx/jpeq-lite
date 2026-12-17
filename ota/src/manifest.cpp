#include "jpeqlite/manifest.hpp"

#include <map>
#include <memory>
#include <utility>

#include "jpeqlite/sha256.hpp"

namespace jpeqlite {
namespace {

// Minimal JSON value + parser, sized for a manifest (kilobytes), with a
// nesting cap so hostile input cannot exhaust the stack.
struct Json {
  enum Type { kNull, kBool, kNumber, kString, kArray, kObject } type = kNull;
  bool boolean = false;
  double number = 0;
  std::string str;
  std::vector<Json> items;
  std::map<std::string, Json> fields;
};

struct Parser {
  std::string_view s;
  size_t pos = 0;
  std::string error;

  bool fail(const char* msg) {
    if (error.empty()) error = msg;
    return false;
  }
  void skip_ws() {
    while (pos < s.size() &&
           (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\n' || s[pos] == '\r'))
      ++pos;
  }
  bool consume(char c) {
    skip_ws();
    if (pos < s.size() && s[pos] == c) {
      ++pos;
      return true;
    }
    return false;
  }
  bool parse_value(Json& out, int depth) {
    if (depth > 16) return fail("nesting too deep");
    skip_ws();
    if (pos >= s.size()) return fail("unexpected end");
    char c = s[pos];
    if (c == '{') return parse_object(out, depth);
    if (c == '[') return parse_array(out, depth);
    if (c == '"') {
      out.type = Json::kString;
      return parse_string(out.str);
    }
    if (c == 't') return parse_literal("true", Json::kBool, true, out);
    if (c == 'f') return parse_literal("false", Json::kBool, false, out);
    if (c == 'n') return parse_literal("null", Json::kNull, false, out);
    return parse_number(out);
  }
  bool parse_literal(const char* lit, Json::Type type, bool value, Json& out) {
    size_t n = std::string_view(lit).size();
    if (s.substr(pos, n) != lit) return fail("bad literal");
    pos += n;
    out.type = type;
    out.boolean = value;
    return true;
  }
  bool parse_number(Json& out) {
    size_t start = pos;
    if (pos < s.size() && s[pos] == '-') ++pos;
    bool any = false;
    while (pos < s.size() &&
           ((s[pos] >= '0' && s[pos] <= '9') || s[pos] == '.' ||
            s[pos] == 'e' || s[pos] == 'E' || s[pos] == '+' || s[pos] == '-')) {
      if (s[pos] >= '0' && s[pos] <= '9') any = true;
      ++pos;
    }
    if (!any) return fail("bad number");
    try {
      out.number = std::stod(std::string(s.substr(start, pos - start)));
    } catch (...) {
      return fail("bad number");
    }
    out.type = Json::kNumber;
    return true;
  }
  bool parse_string(std::string& out) {
    if (pos >= s.size() || s[pos] != '"') return fail("expected string");
    ++pos;
    out.clear();
    while (pos < s.size()) {
      char c = s[pos++];
      if (c == '"') return true;
      if (static_cast<unsigned char>(c) < 0x20) return fail("control char in string");
      if (c != '\\') {
        out.push_back(c);
        continue;
      }
      if (pos >= s.size()) return fail("bad escape");
      char e = s[pos++];
      switch (e) {
        case '"': out.push_back('"'); break;
        case '\\': out.push_back('\\'); break;
        case '/': out.push_back('/'); break;
        case 'b': out.push_back('\b'); break;
        case 'f': out.push_back('\f'); break;
        case 'n': out.push_back('\n'); break;
        case 'r': out.push_back('\r'); break;
        case 't': out.push_back('\t'); break;
        case 'u': {
          uint32_t cp = 0;
          if (!parse_hex4(cp)) return false;
          if (cp >= 0xD800 && cp <= 0xDBFF) {  // surrogate pair
            if (pos + 1 < s.size() && s[pos] == '\\' && s[pos + 1] == 'u') {
              pos += 2;
              uint32_t lo = 0;
              if (!parse_hex4(lo)) return false;
              if (lo < 0xDC00 || lo > 0xDFFF) return fail("bad surrogate pair");
              cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
            } else {
              return fail("lone surrogate");
            }
          }
          append_utf8(out, cp);
          break;
        }
        default: return fail("bad escape");
      }
    }
    return fail("unterminated string");
  }
  bool parse_hex4(uint32_t& out) {
    if (pos + 4 > s.size()) return fail("bad \\u escape");
    out = 0;
    for (int i = 0; i < 4; ++i) {
      char c = s[pos++];
      out <<= 4;
      if (c >= '0' && c <= '9') out |= uint32_t(c - '0');
      else if (c >= 'a' && c <= 'f') out |= uint32_t(c - 'a' + 10);
      else if (c >= 'A' && c <= 'F') out |= uint32_t(c - 'A' + 10);
      else return fail("bad \\u escape");
    }
    return true;
  }
  static void append_utf8(std::string& out, uint32_t cp) {
    if (cp < 0x80) {
      out.push_back(char(cp));
    } else if (cp < 0x800) {
      out.push_back(char(0xC0 | (cp >> 6)));
      out.push_back(char(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
      out.push_back(char(0xE0 | (cp >> 12)));
      out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back(char(0x80 | (cp & 0x3F)));
    } else {
      out.push_back(char(0xF0 | (cp >> 18)));
      out.push_back(char(0x80 | ((cp >> 12) & 0x3F)));
      out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back(char(0x80 | (cp & 0x3F)));
    }
  }
  bool parse_array(Json& out, int depth) {
    out.type = Json::kArray;
    ++pos;  // '['
    if (consume(']')) return true;
    while (true) {
      Json item;
      if (!parse_value(item, depth + 1)) return false;
      out.items.push_back(std::move(item));
      if (consume(']')) return true;
      if (!consume(',')) return fail("expected ',' or ']'");
    }
  }
  bool parse_object(Json& out, int depth) {
    out.type = Json::kObject;
    ++pos;  // '{'
    if (consume('}')) return true;
    while (true) {
      skip_ws();
      std::string key;
      if (!parse_string(key)) return false;
      if (!consume(':')) return fail("expected ':'");
      Json value;
      if (!parse_value(value, depth + 1)) return false;
      if (!out.fields.emplace(key, std::move(value)).second)
        return fail("duplicate key");
      if (consume('}')) return true;
      if (!consume(',')) return fail("expected ',' or '}'");
    }
  }
};

const Json* field(const Json& obj, const char* name) {
  auto it = obj.fields.find(name);
  return it == obj.fields.end() ? nullptr : &it->second;
}
bool get_string(const Json& obj, const char* name, std::string& out) {
  const Json* v = field(obj, name);
  if (v == nullptr || v->type != Json::kString) return false;
  out = v->str;
  return true;
}
bool ends_with(const std::string& s, const char* suffix) {
  std::string_view sv(s), suf(suffix);
  return sv.size() >= suf.size() && sv.substr(sv.size() - suf.size()) == suf;
}
std::string basename_of(const std::string& path) {
  size_t slash = path.find_last_of('/');
  return slash == std::string::npos ? path : path.substr(slash + 1);
}
// Authority (host or host:port) and scheme of an http(s) URL.
// Returns "" for anything else, including userinfo forms.
std::string authority_of(const std::string& url, bool& is_https) {
  size_t pos = 0;
  if (url.rfind("https://", 0) == 0) {
    is_https = true;
    pos = 8;
  } else if (url.rfind("http://", 0) == 0) {
    is_https = false;
    pos = 7;
  } else {
    return "";
  }
  size_t end = url.find('/', pos);
  std::string authority =
      url.substr(pos, end == std::string::npos ? std::string::npos
                                               : end - pos);
  if (authority.empty() ||
      authority.find('@') != std::string::npos)
    return "";
  return authority;
}

}  // namespace

bool parse_version(std::string_view s, Version& out) {
  if (!s.empty() && (s[0] == 'v' || s[0] == 'V')) s.remove_prefix(1);
  uint32_t parts[3] = {0, 0, 0};
  size_t part = 0;
  bool any_digit = false;
  for (size_t i = 0; i <= s.size(); ++i) {
    if (i == s.size() || s[i] == '.') {
      if (!any_digit || part > 2) return false;
      ++part;
      any_digit = false;
      continue;
    }
    if (s[i] < '0' || s[i] > '9') return false;
    if (part > 2) return false;
    parts[part] = parts[part] * 10 + uint32_t(s[i] - '0');
    if (parts[part] > 100000) return false;
    any_digit = true;
  }
  if (part != 3) return false;
  out = Version{parts[0], parts[1], parts[2]};
  return true;
}

int compare_version(const Version& a, const Version& b) {
  if (a.major != b.major) return a.major < b.major ? -1 : 1;
  if (a.minor != b.minor) return a.minor < b.minor ? -1 : 1;
  if (a.patch != b.patch) return a.patch < b.patch ? -1 : 1;
  return 0;
}

bool parse_manifest(std::string_view json, Manifest& out, std::string& error) {
  Parser p{json, 0, ""};
  Json root;
  if (!p.parse_value(root, 0)) {
    error = p.error;
    return false;
  }
  p.skip_ws();
  if (p.pos != json.size()) {
    error = "trailing data after manifest";
    return false;
  }
  if (root.type != Json::kObject) {
    error = "manifest is not an object";
    return false;
  }
  Manifest m;
  const Json* schema = field(root, "schema");
  if (schema == nullptr || schema->type != Json::kNumber) {
    error = "missing numeric schema";
    return false;
  }
  m.schema = static_cast<uint32_t>(schema->number);
  if (!get_string(root, "version", m.version_text) ||
      !parse_version(m.version_text, m.version)) {
    error = "missing or unparsable version";
    return false;
  }
  get_string(root, "released_at", m.released_at);
  get_string(root, "notes", m.notes);
  get_string(root, "signature", m.signature_hex);
  std::string min_fw;
  if (get_string(root, "min_firmware", min_fw)) {
    if (!parse_version(min_fw, m.min_firmware)) {
      error = "unparsable min_firmware";
      return false;
    }
    m.has_min_firmware = true;
  }
  const Json* files = field(root, "files");
  if (files == nullptr || files->type != Json::kArray || files->items.empty()) {
    error = "missing or empty files array";
    return false;
  }
  for (const Json& f : files->items) {
    if (f.type != Json::kObject) {
      error = "file entry is not an object";
      return false;
    }
    ManifestEntry e;
    std::string kind;
    const Json* size = field(f, "size");
    if (!get_string(f, "path", e.path) || !get_string(f, "url", e.url) ||
        !get_string(f, "sha256", e.sha256) || !get_string(f, "kind", kind) ||
        size == nullptr || size->type != Json::kNumber || size->number < 0) {
      error = "file entry missing path/url/sha256/kind/size";
      return false;
    }
    e.size = static_cast<uint64_t>(size->number);
    if (kind == "firmware") {
      e.kind = EntryKind::kFirmware;
    } else if (kind == "dictionary") {
      e.kind = EntryKind::kDictionary;
    } else {
      error = "unknown entry kind: " + kind;
      return false;
    }
    m.files.push_back(std::move(e));
  }
  out = std::move(m);
  return true;
}

std::vector<std::string> validate_manifest(const Manifest& m,
                                           const ValidateOptions& opt) {
  std::vector<std::string> problems;
  if (m.schema != 1) problems.push_back("unsupported schema");
  // Signature form: HMAC-SHA256, 64 lower hex (manifest_sign.hpp).
  if (opt.require_signature && !is_lower_hex(m.signature_hex, 64))
    problems.push_back("signature required but missing/malformed");
  if (!m.signature_hex.empty() && !is_lower_hex(m.signature_hex, 64))
    problems.push_back("malformed signature");
  if (m.has_min_firmware &&
      compare_version(opt.current_firmware, m.min_firmware) < 0)
    problems.push_back("running firmware is older than min_firmware");

  int firmware_entries = 0;
  uint64_t dictionary_total = 0;
  bool has_firmware = false, has_dictionary = false;
  for (size_t i = 0; i < m.files.size(); ++i) {
    const ManifestEntry& e = m.files[i];
    for (size_t j = 0; j < i; ++j) {
      if (m.files[j].path == e.path)
        problems.push_back("duplicate path: " + e.path);
    }
    // Path safety: relative, no traversal, no backslashes, no config/state.
    if (e.path.empty() || e.path[0] == '/' ||
        e.path.find("..") != std::string::npos ||
        e.path.find('\\') != std::string::npos ||
        e.path.find("//") != std::string::npos)
      problems.push_back("unsafe path: " + e.path);
    std::string base = basename_of(e.path);
    if (base == "config.json" || base.rfind("state", 0) == 0 ||
        ends_with(base, ".state") || ends_with(base, ".queue"))
      problems.push_back("config/state file must never be updated: " + e.path);
    // URL safety: https + authority allowlist.  http only in the
    // unsigned/local form (allow_http) and only to an allowed
    // authority -- the operator-configured LAN host.
    bool is_https = false;
    std::string authority = authority_of(e.url, is_https);
    if (authority.empty()) {
      problems.push_back("url is not http(s) without userinfo: " +
                         e.url);
    } else if (!is_https && !opt.allow_http) {
      problems.push_back("url is not https: " + e.url);
    } else if (!opt.allowed_hosts.empty()) {
      bool ok = false;
      for (const std::string& h : opt.allowed_hosts)
        ok = ok || (h == authority);
      if (!ok)
        problems.push_back("url host not allowed: " + authority);
    }
    if (!is_lower_hex(e.sha256, 64))
      problems.push_back("sha256 malformed for " + e.path);
    if (e.size == 0) problems.push_back("zero size for " + e.path);

    if (e.kind == EntryKind::kFirmware) {
      has_firmware = true;
      ++firmware_entries;
      if (!ends_with(e.path, ".bin"))
        problems.push_back("firmware entry must be .bin: " + e.path);
      if (e.size > opt.max_firmware_size)
        problems.push_back("firmware larger than one OTA slot");
    } else {
      has_dictionary = true;
      dictionary_total += e.size;
      if (!ends_with(e.path, ".json") && !ends_with(e.path, ".dict"))
        problems.push_back("dictionary entry must be .json or .dict: " + e.path);
    }
  }
  if (firmware_entries > 1)
    problems.push_back("more than one firmware entry");
  if (dictionary_total > opt.max_dictionary_total)
    problems.push_back("dictionary generation exceeds size cap");

  // Version direction. Firmware and dictionary versions move independently:
  // a dictionary-only manifest is compared with the dictionary version.
  if (!opt.allow_downgrade) {
    if (has_firmware &&
        compare_version(m.version, opt.current_firmware) <= 0)
      problems.push_back("firmware version is not newer than running");
    if (has_dictionary && !has_firmware &&
        compare_version(m.version, opt.current_dictionary) <= 0)
      problems.push_back("dictionary version is not newer than installed");
  }
  return problems;
}

}  // namespace jpeqlite

#include "json_min.h"

#include <cmath>
#include <cstdlib>

namespace jpeq_lite::detail {
namespace {

constexpr std::size_t kMaxInput = 64 * 1024;
constexpr int kMaxDepth = 16;
constexpr std::size_t kMaxNodes = 2048;
constexpr std::size_t kMaxString = 4096;

struct Parser {
  const char* p;
  const char* end;
  std::size_t nodes = 0;
  bool ok = true;

  void ws() {
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) ++p;
  }
  bool consume(char c) {
    ws();
    if (p < end && *p == c) { ++p; return true; }
    return false;
  }
  static void appendUtf8(std::string& out, uint32_t cp) {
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
  bool hex4(uint32_t& v) {
    if (end - p < 4) return false;
    v = 0;
    for (int i = 0; i < 4; ++i) {
      char c = *p++;
      v <<= 4;
      if (c >= '0' && c <= '9') v |= static_cast<uint32_t>(c - '0');
      else if (c >= 'a' && c <= 'f') v |= static_cast<uint32_t>(c - 'a' + 10);
      else if (c >= 'A' && c <= 'F') v |= static_cast<uint32_t>(c - 'A' + 10);
      else return false;
    }
    return true;
  }
  bool parseString(std::string& out) {
    if (p >= end || *p != '"') return false;
    ++p;
    out.clear();
    while (p < end) {
      unsigned char c = static_cast<unsigned char>(*p++);
      if (c == '"') return true;
      if (c < 0x20) return false;
      if (c == '\\') {
        if (p >= end) return false;
        char e = *p++;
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
            uint32_t cp;
            if (!hex4(cp)) return false;
            if (cp >= 0xD800 && cp <= 0xDBFF) {
              if (end - p >= 6 && p[0] == '\\' && p[1] == 'u') {
                p += 2;
                uint32_t lo;
                if (!hex4(lo) || lo < 0xDC00 || lo > 0xDFFF) return false;
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
              } else {
                return false;  // unpaired surrogate
              }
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
    return false;  // unterminated
  }
  bool parseValue(Json& out, int depth) {
    if (!ok || depth > kMaxDepth || ++nodes > kMaxNodes) { ok = false; return false; }
    ws();
    if (p >= end) { ok = false; return false; }
    char c = *p;
    if (c == '{') {
      ++p;
      out.type = Json::Type::kObject;
      if (consume('}')) return true;
      while (true) {
        ws();
        std::string key;
        if (!parseString(key)) { ok = false; return false; }
        if (!consume(':')) { ok = false; return false; }
        Json val;
        if (!parseValue(val, depth + 1)) return false;
        out.object.emplace_back(std::move(key), std::move(val));
        if (consume('}')) return true;
        if (!consume(',')) { ok = false; return false; }
      }
    }
    if (c == '[') {
      ++p;
      out.type = Json::Type::kArray;
      if (consume(']')) return true;
      while (true) {
        Json val;
        if (!parseValue(val, depth + 1)) return false;
        out.array.push_back(std::move(val));
        if (consume(']')) return true;
        if (!consume(',')) { ok = false; return false; }
      }
    }
    if (c == '"') {
      out.type = Json::Type::kString;
      if (!parseString(out.str)) { ok = false; return false; }
      return true;
    }
    if (c == 't' && end - p >= 4 && std::string(p, p + 4) == "true") {
      p += 4; out.type = Json::Type::kBool; out.boolean = true; return true;
    }
    if (c == 'f' && end - p >= 5 && std::string(p, p + 5) == "false") {
      p += 5; out.type = Json::Type::kBool; out.boolean = false; return true;
    }
    if (c == 'n' && end - p >= 4 && std::string(p, p + 4) == "null") {
      p += 4; out.type = Json::Type::kNull; return true;
    }
    // Number: strict-ish scan, then strtod.
    const char* start = p;
    if (p < end && *p == '-') ++p;
    bool digits = false;
    while (p < end && *p >= '0' && *p <= '9') { ++p; digits = true; }
    if (p < end && *p == '.') {
      ++p;
      bool frac = false;
      while (p < end && *p >= '0' && *p <= '9') { ++p; frac = true; }
      if (!frac) { ok = false; return false; }
    }
    if (p < end && (*p == 'e' || *p == 'E')) {
      ++p;
      if (p < end && (*p == '+' || *p == '-')) ++p;
      bool exp = false;
      while (p < end && *p >= '0' && *p <= '9') { ++p; exp = true; }
      if (!exp) { ok = false; return false; }
    }
    if (!digits) { ok = false; return false; }
    out.type = Json::Type::kNumber;
    out.number = std::strtod(std::string(start, p).c_str(), nullptr);
    if (!std::isfinite(out.number)) { ok = false; return false; }
    return true;
  }
};

}  // namespace

bool parseJson(const std::string& input, Json& out) {
  if (input.size() > kMaxInput) return false;
  Parser ps{input.data(), input.data() + input.size()};
  Json value;
  if (!ps.parseValue(value, 0)) return false;
  ps.ws();
  if (ps.p != ps.end) return false;  // trailing garbage
  out = std::move(value);
  return true;
}

}  // namespace jpeq_lite::detail

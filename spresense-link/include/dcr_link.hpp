// dcr_link.hpp -- JPEQ Lite (ESP32S3) side of the SPRESENSE DC Report link.
// Protocol: ../protocol-v0.1.md ($DCR1 frames; also accepts legacy $QZQSM).
//
// Portable C++17, no Arduino / ESP-IDF dependency, no heap allocation in the
// parse path except std::string keys in the arbiter.  Field names mirror the
// structured dict consumed by dcr_render.py (logic-completeness-2026-12-13),
// so a decoded message can be handed to an equivalent renderer unchanged.
//
// Bit positions: MT43 from the vendored QZQSM 1.4.0 decode_dc*() functions
// (sketches/DcReportManagerTx/QZQSM.cpp, get_val(start, width), 0-based from
// the first preamble bit); MT44 from IS-QZSS-DCX-004 (PAB 8 + MT 6 + SD 10 +
// CAMF 122 + EM 74 + Reserved 6 + CRC 24 = 250 bits).
#pragma once

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace dcr {

// ---------------------------------------------------------------- framing
inline uint16_t crc16Ccitt(const char* data, size_t len) {
  uint16_t crc = 0xFFFF;
  for (size_t i = 0; i < len; ++i) {
    crc ^= static_cast<uint16_t>(static_cast<uint8_t>(data[i])) << 8;
    for (int b = 0; b < 8; ++b)
      crc = (crc & 0x8000) ? static_cast<uint16_t>((crc << 1) ^ 0x1021)
                           : static_cast<uint16_t>(crc << 1);
  }
  return crc;
}

enum class FrameKind { kReport, kHeartbeat, kLegacyQzqsm };

struct Frame {
  FrameKind kind = FrameKind::kReport;
  int version = 0;        // $DCR1 protocol version (1); 0 for $QZQSM
  uint32_t seq = 0;       // sender sequence (0 for $QZQSM)
  int64_t rxEpoch = 0;    // receiver reception time, unix seconds (0 = n/a)
  int svid = 0;           // QZSS satellite id (55/56/57/58/61), 0 = unknown
  int mt = 0;             // 43 / 44 / 63
  uint32_t flags = 0;     // bit0 test/training, bit1 dup-per-receiver
  std::array<uint8_t, 32> raw{};  // 250-bit message, MSB first, tail zeroed
  // heartbeat only:
  uint32_t hbRxFrames = 0, hbBadSentences = 0, hbLastFrameAgeSec = 0;
};

inline bool isTestFlag(const Frame& f) { return (f.flags & 1u) != 0; }

namespace detail {
inline int hexVal(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}
// Split "a,b,c" in place-ish; returns fields (no allocation of substrings
// beyond the vector of views into a scratch copy the caller owns).
inline std::vector<std::string> split(const std::string& s) {
  std::vector<std::string> out;
  size_t pos = 0;
  while (true) {
    size_t comma = s.find(',', pos);
    if (comma == std::string::npos) { out.push_back(s.substr(pos)); break; }
    out.push_back(s.substr(pos, comma - pos));
    pos = comma + 1;
  }
  return out;
}
// Strict decimal field: digits only (optional leading '-' when
// signed), the whole field must match, and the value must lie in
// [lo, hi].  std::stoi/stoul accept prefixes ("56abc" -> 56),
// leading spaces and '+' and throw on overflow; the QZQSM svid
// parse sat outside the try block, so a malformed UART line
// could throw through the satellite task (2026-12-22 audit).
inline bool parseIntStrict(const std::string& text, int64_t lo,
                           int64_t hi, int64_t& out) {
  if (text.empty() || text.size() > 19) return false;
  size_t i = 0;
  bool neg = false;
  if (text[0] == '-') {
    if (lo >= 0) return false;
    neg = true;
    i = 1;
    if (text.size() == 1) return false;
  }
  uint64_t v = 0;
  for (; i < text.size(); ++i) {
    char c = text[i];
    if (c < '0' || c > '9') return false;
    v = v * 10 + static_cast<uint64_t>(c - '0');
    if (v > 9223372036854775808ull) return false;
  }
  int64_t val;
  if (neg) {
    val = (v == 9223372036854775808ull)
              ? INT64_MIN
              : -static_cast<int64_t>(v);
  } else {
    if (v > 9223372036854775807ull) return false;
    val = static_cast<int64_t>(v);
  }
  if (val < lo || val > hi) return false;
  out = val;
  return true;
}
inline bool parseHexStrict(const std::string& text, uint32_t& out) {
  if (text.empty() || text.size() > 8) return false;
  uint32_t v = 0;
  for (char c : text) {
    int d = hexVal(c);
    if (d < 0) return false;
    v = (v << 4) | static_cast<uint32_t>(d);
  }
  out = v;
  return true;
}
inline bool parseHex63(const std::string& hex, std::array<uint8_t, 32>& raw) {
  if (hex.size() != 63) return false;
  raw.fill(0);
  for (int i = 0; i < 63; ++i) {
    int v = hexVal(hex[i]);
    if (v < 0) return false;
    if (i < 62) {
      if (i % 2 == 0) raw[i / 2] = static_cast<uint8_t>(v << 4);
      else raw[i / 2] |= static_cast<uint8_t>(v);
    } else {
      raw[31] = static_cast<uint8_t>(v << 4);  // bits 248-249 in top 2 bits
    }
  }
  return true;
}
}  // namespace detail

// Parse one ASCII line (without CRLF).  Accepts:
//   $DCR1,1,<seq>,<rxEpoch>,<svid>,<mt>,<flags>,<63hex>*<CRC16 hex4>
//   $DCR1,H,1,<seq>,<rxEpoch>,<rxFrames>,<bad>,<lastFrameAgeSec>*<CRC16>
//   $QZQSM,<svid>,<63hex>*<XOR hex2>            (legacy, UART tap)
// Returns false on any format/checksum error; `out` is then untouched in
// the fields that matter (callers must check the return value).
inline bool parseLine(const std::string& lineIn, Frame& out) {
  std::string line = lineIn;
  while (!line.empty() && (line.back() == '\r' || line.back() == '\n' ||
                           line.back() == ' '))
    line.pop_back();
  if (line.size() < 8 || line[0] != '$') return false;
  size_t star = line.rfind('*');
  if (star == std::string::npos) return false;
  std::string body = line.substr(1, star - 1);       // between '$' and '*'
  std::string csText = line.substr(star + 1);
  auto fields = detail::split(body);
  if (fields.empty()) return false;

  if (fields[0] == "QZQSM") {
    if (fields.size() != 3 || csText.size() != 2) return false;
    int hi = detail::hexVal(csText[0]), lo = detail::hexVal(csText[1]);
    if (hi < 0 || lo < 0) return false;
    uint8_t cs = 0;
    for (char c : body) cs ^= static_cast<uint8_t>(c);
    if (cs != static_cast<uint8_t>((hi << 4) | lo)) return false;
    Frame f;
    f.kind = FrameKind::kLegacyQzqsm;
    int64_t svid = 0;
    if (!detail::parseIntStrict(fields[1], 0, 1023, svid))
      return false;
    f.svid = static_cast<int>(svid);
    if (!detail::parseHex63(fields[2], f.raw)) return false;
    f.mt = (f.raw[1] >> 2) & 0x3F;
    out = f;
    return true;
  }
  if (fields[0] != "DCR1" || csText.size() != 4) return false;
  uint16_t want = 0;
  for (char c : csText) {
    int v = detail::hexVal(c);
    if (v < 0) return false;
    want = static_cast<uint16_t>((want << 4) | v);
  }
  if (crc16Ccitt(body.data(), body.size()) != want) return false;

  Frame f;
  // Every numeric field is strict-parsed (whole field, range
  // checked); no std::stoi/stoul anywhere in the parse path, so
  // a malformed line can never throw (2026-12-22 audit).
  auto num = [](const std::string& t, int64_t lo, int64_t hi,
                int64_t& v) {
    return detail::parseIntStrict(t, lo, hi, v);
  };
  int64_t v = 0;
  if (fields.size() >= 2 && fields[1] == "H") {
    if (fields.size() != 8) return false;
    f.kind = FrameKind::kHeartbeat;
    if (!num(fields[2], 0, 99, v)) return false;
    f.version = static_cast<int>(v);
    if (!num(fields[3], 0, 4294967295ll, v)) return false;
    f.seq = static_cast<uint32_t>(v);
    if (!num(fields[4], 0, 4102444800ll, v)) return false;
    f.rxEpoch = v;
    if (!num(fields[5], 0, 4294967295ll, v)) return false;
    f.hbRxFrames = static_cast<uint32_t>(v);
    if (!num(fields[6], 0, 4294967295ll, v)) return false;
    f.hbBadSentences = static_cast<uint32_t>(v);
    if (!num(fields[7], 0, 4294967295ll, v)) return false;
    f.hbLastFrameAgeSec = static_cast<uint32_t>(v);
  } else {
    if (fields.size() != 8) return false;
    f.kind = FrameKind::kReport;
    if (!num(fields[1], 0, 99, v)) return false;
    f.version = static_cast<int>(v);
    if (!num(fields[2], 0, 4294967295ll, v)) return false;
    f.seq = static_cast<uint32_t>(v);
    if (!num(fields[3], 0, 4102444800ll, v)) return false;
    f.rxEpoch = v;
    if (!num(fields[4], 0, 1023, v)) return false;
    f.svid = static_cast<int>(v);
    if (!num(fields[5], 0, 63, v)) return false;
    f.mt = static_cast<int>(v);
    if (!detail::parseHexStrict(fields[6], f.flags)) return false;
    if (!detail::parseHex63(fields[7], f.raw)) return false;
    int mtInRaw = (f.raw[1] >> 2) & 0x3F;
    if (mtInRaw != f.mt) return false;  // envelope must agree with payload
  }
  out = f;
  return true;
}

// ------------------------------------------------------------- bit access
inline uint64_t getVal(const std::array<uint8_t, 32>& buf, int start, int width) {
  uint64_t v = 0;
  for (int i = 0; i < width; ++i) {
    int bit = start + i;
    v = (v << 1) | ((buf[bit / 8] >> (7 - (bit % 8))) & 1u);
  }
  return v;
}
inline int gi(const std::array<uint8_t, 32>& b, int s, int w) {
  return static_cast<int>(getVal(b, s, w));
}

// ------------------------------------------------------------------ MT43
struct Mt43Site { int a = 0, b = 0, c = 0, d = 0; int64_t pl = 0; };
// Generic site rows; per-category meaning is documented in protocol-v0.1.md
// and at each decode branch below (a/b/c/d = the category's small fields,
// pl = target code).  This keeps one struct for all 12 categories while the
// renderer mapping stays explicit.
struct Mt43 {
  int rc = 0, dc = 0, it = 0, vn = 0;
  int atMo = 0, atD = 0, atH = 0, atMi = 0;  // announcement time, UTC
  bool test = false;                          // rc == 7
  // category fields (only the row for `dc` is meaningful)
  int lgL = 0, lgU = 0;                       // Dc1 long-period lower/upper
  std::array<int, 3> co{0, 0, 0};             // Dc1/Dc2/Dc5 notice codes
  int otD = 0, otH = 0, otM = 0;              // Dc1/Dc2/Dc3 origin time (UTC)
  int de = 0, ma = 0, ep = 0;                 // depth/magnitude/epicenter codes
  int ll = 0, ul = 0;                         // Dc1 intensity lower/upper
  std::array<uint32_t, 3> plBits{0, 0, 0};    // Dc1 region bitmap 32+32+16
  int latNs = 0, latD = 0, latM = 0, latS = 0;
  int lonEw = 0, lonD = 0, lonM = 0, lonS = 0;
  int is = 0, pn = 0, pm = 0;                 // Dc4 serial/page/pages
  std::array<char, 19> te{};                  // Dc4 headline, 18 bytes + NUL
  int dw = 0;                                 // Dc5/Dc8/Dc9(Dw1) warning code
  int tp = 0;                                 // Dc6 potential
  int du = 0;                                 // Dc8 ambiguity / Dc12 duration
  int tdD = 0, tdH = 0, tdM = 0;              // Dc8/Dc9 event date-time (UTC)
  int vo = 0;                                 // Dc8/Dc9 volcano code
  int ar = 0;                                 // Dc10 area class
  int btD = 0, btH = 0, btM = 0;              // Dc12 base time (UTC)
  int dt = 0, tn = 0, sr = 0, ic = 0, pr = 0, w1 = 0, w2 = 0;  // Dc12
  std::vector<Mt43Site> sites;
};

inline bool decodeMt43(const std::array<uint8_t, 32>& b, Mt43& m) {
  if (gi(b, 8, 6) != 43) return false;
  m = Mt43{};
  m.rc = gi(b, 14, 3); m.dc = gi(b, 17, 4);
  m.atMo = gi(b, 21, 4); m.atD = gi(b, 25, 5);
  m.atH = gi(b, 30, 5);  m.atMi = gi(b, 35, 6);
  m.it = gi(b, 41, 2);
  m.vn = gi(b, 214, 6);  // Vn: bits 215-220 (1-based), after the data field
  m.test = (m.rc == 7);
  switch (m.dc) {
    case 1:
      m.lgL = gi(b, 47, 3); m.lgU = gi(b, 50, 3);
      for (int i = 0; i < 3; ++i) m.co[i] = gi(b, 53 + 9 * i, 9);
      m.otD = gi(b, 80, 5); m.otH = gi(b, 85, 5); m.otM = gi(b, 90, 6);
      m.de = gi(b, 96, 9); m.ma = gi(b, 105, 7); m.ep = gi(b, 112, 10);
      m.ll = gi(b, 122, 4); m.ul = gi(b, 126, 4);
      m.plBits = {static_cast<uint32_t>(getVal(b, 130, 32)),
                  static_cast<uint32_t>(getVal(b, 162, 32)),
                  static_cast<uint32_t>(getVal(b, 194, 16))};
      break;
    case 2:
      for (int i = 0; i < 3; ++i) m.co[i] = gi(b, 53 + 9 * i, 9);
      m.otD = gi(b, 80, 5); m.otH = gi(b, 85, 5); m.otM = gi(b, 90, 6);
      m.de = gi(b, 96, 9); m.ma = gi(b, 105, 7); m.ep = gi(b, 112, 10);
      m.latNs = gi(b, 122, 1); m.latD = gi(b, 123, 7);
      m.latM = gi(b, 130, 6);  m.latS = gi(b, 136, 6);
      m.lonEw = gi(b, 142, 1); m.lonD = gi(b, 143, 8);
      m.lonM = gi(b, 151, 6);  m.lonS = gi(b, 157, 6);
      break;
    case 3:  // sites: a=Es intensity, pl=prefecture code
      m.otD = gi(b, 53, 5); m.otH = gi(b, 58, 5); m.otM = gi(b, 63, 6);
      for (int i = 0; i < 16; ++i)
        m.sites.push_back({gi(b, 69 + 9 * i, 3), 0, 0, 0, gi(b, 72 + 9 * i, 6)});
      break;
    case 4:
      m.is = gi(b, 53, 4);
      for (int i = 0; i < 18; ++i) m.te[i] = static_cast<char>(gi(b, 57 + 8 * i, 8));
      m.te[18] = '\0';
      m.pn = gi(b, 201, 6); m.pm = gi(b, 207, 6);
      break;
    case 5:  // sites: a=TaD class, b=TaH, c=TaM, d=Th height, pl=region
      for (int i = 0; i < 3; ++i) m.co[i] = gi(b, 53 + 9 * i, 9);
      m.dw = gi(b, 80, 4);
      for (int i = 0; i < 5; ++i)
        m.sites.push_back({gi(b, 84 + 26 * i, 1), gi(b, 85 + 26 * i, 5),
                           gi(b, 90 + 26 * i, 6), gi(b, 96 + 26 * i, 4),
                           gi(b, 100 + 26 * i, 10)});
      break;
    case 6:  // sites: a=TaD, b=TaH, c=TaM, d=Th height, pl=coastal region
      m.tp = gi(b, 53, 3);
      for (int i = 0; i < 5; ++i)
        m.sites.push_back({gi(b, 56 + 28 * i, 1), gi(b, 57 + 28 * i, 5),
                           gi(b, 62 + 28 * i, 6), gi(b, 68 + 28 * i, 9),
                           gi(b, 77 + 28 * i, 7)});
      break;
    case 8:  // sites: pl=municipality code (23 bit)
      m.du = gi(b, 50, 3);
      m.tdD = gi(b, 53, 5); m.tdH = gi(b, 58, 5); m.tdM = gi(b, 63, 6);
      m.dw = gi(b, 69, 7); m.vo = gi(b, 76, 12);
      for (int i = 0; i < 5; ++i)
        m.sites.push_back({0, 0, 0, 0, gi(b, 88 + 23 * i, 23)});
      break;
    case 9:  // sites: a=Ho hours class, b=Dw2 phenomenon, pl=municipality
      m.tdD = gi(b, 53, 5); m.tdH = gi(b, 58, 5); m.tdM = gi(b, 63, 6);
      m.dw = gi(b, 69, 2); m.vo = gi(b, 71, 12);
      for (int i = 0; i < 4; ++i)
        m.sites.push_back({gi(b, 83 + 29 * i, 3), gi(b, 86 + 29 * i, 3),
                           0, 0, gi(b, 89 + 29 * i, 23)});
      break;
    case 10:  // sites: a=Ww warning code, pl=region code (19 bit)
      m.ar = gi(b, 53, 3);
      for (int i = 0; i < 6; ++i)
        m.sites.push_back({gi(b, 56 + 24 * i, 5), 0, 0, 0,
                           gi(b, 61 + 24 * i, 19)});
      break;
    case 11:  // sites: a=Lv level, pl=river/region code (40 bit)
      for (int i = 0; i < 3; ++i) {
        uint64_t pl = (getVal(b, 57 + 44 * i, 20) << 20) |
                      getVal(b, 77 + 44 * i, 20);
        m.sites.push_back({gi(b, 53 + 44 * i, 4), 0, 0, 0,
                           static_cast<int64_t>(pl)});
      }
      break;
    case 12:
      m.btD = gi(b, 53, 5); m.btH = gi(b, 58, 5); m.btM = gi(b, 63, 6);
      m.dt = gi(b, 69, 3); m.du = gi(b, 80, 7); m.tn = gi(b, 87, 7);
      m.sr = gi(b, 94, 4); m.ic = gi(b, 98, 4);
      m.latNs = gi(b, 102, 1); m.latD = gi(b, 103, 7);
      m.latM = gi(b, 110, 6);  m.latS = gi(b, 116, 6);
      m.lonEw = gi(b, 122, 1); m.lonD = gi(b, 123, 8);
      m.lonM = gi(b, 131, 6);  m.lonS = gi(b, 137, 6);
      m.pr = gi(b, 143, 11); m.w1 = gi(b, 154, 7); m.w2 = gi(b, 161, 7);
      break;
    case 14:  // sites: a=Dw marine warning, pl=sea region (14 bit)
      for (int i = 0; i < 8; ++i)
        m.sites.push_back({gi(b, 53 + 19 * i, 5), 0, 0, 0,
                           gi(b, 58 + 19 * i, 14)});
      break;
    default:
      return false;  // Dc 7 / 13 unused, others unknown: caller logs raw
  }
  return true;
}

// ------------------------------------------------------------------ MT44
struct Mt44 {
  int sdmt = 0, sdm = 0;
  int a1 = 0, a2 = 0, a3 = 0, a4 = 0, a5 = 0, a6 = 0, a7 = 0, a8 = 0;
  int a9 = 0, a10 = 0, a11 = 0;
  int a12 = 0, a13 = 0, a14 = 0, a15 = 0, a16 = 0, a17 = 0, a18 = 0;
  // Extended Message, interpretation depends on a2/a3 (see protocol doc):
  int ex1 = 0, ex2 = 0, ex3 = 0, ex4 = 0, ex5 = 0, ex6 = 0, ex7 = 0;
  int ex8 = 0;
  uint64_t ex9 = 0;                 // 64-bit target list (J-ALERT)
  std::array<uint8_t, 9> ex11{};    // 68-bit overseas area, raw
  int vn = 0;
  bool test = false;  // a1==0, hazard 13/113, or Japan instruction 126/136
  // Which field(s) made it a test ("A1=0", "A4=13", "A11=126",
  // comma-joined when several), "" when not a test.  Logged by
  // the caller so a [[TEST]] prefix is always explainable from
  // the log alone (2026-12-22 audit).  Static storage only.
  const char* test_reason = "";
  bool empty = false; // CAMF+EM all zero (null DCX)
};

inline bool decodeMt44(const std::array<uint8_t, 32>& b, Mt44& m) {
  if (gi(b, 8, 6) != 44) return false;
  m = Mt44{};
  m.sdmt = gi(b, 14, 1); m.sdm = gi(b, 15, 9);
  int p = 24;  // CAMF start
  auto take = [&](int w) { int v = gi(b, p, w); p += w; return v; };
  m.a1 = take(2); m.a2 = take(9); m.a3 = take(5); m.a4 = take(7);
  m.a5 = take(2); m.a6 = take(1); m.a7 = take(14); m.a8 = take(2);
  m.a9 = take(1); m.a10 = take(3); m.a11 = take(10);
  m.a12 = take(16); m.a13 = take(17); m.a14 = take(5); m.a15 = take(5);
  m.a16 = take(6); m.a17 = take(2); m.a18 = take(15);
  // p == 146, EM is 74 bits: 146..219, then Reserved 6, CRC 24.
  m.ex1 = gi(b, 146, 16); m.ex2 = gi(b, 162, 1);
  m.ex3 = gi(b, 163, 17); m.ex4 = gi(b, 180, 17);
  m.ex5 = gi(b, 197, 5);  m.ex6 = gi(b, 202, 5); m.ex7 = gi(b, 207, 7);
  m.ex8 = gi(b, 146, 1);  m.ex9 = getVal(b, 147, 64);
  for (int i = 0; i < 68; ++i)
    if (gi(b, 146 + i, 1)) m.ex11[i / 8] |= static_cast<uint8_t>(0x80 >> (i % 8));
  m.vn = gi(b, 214, 6);
  // Null DCX as actually broadcast carries A2=111 (Japan)
  // with every other CAMF/EM field zero and Vn=0
  // (2026-12-19 16:21 raw C6B2E40DE0...).  Requiring
  // A2==0 missed it and it was sent as a TEST telegram.
  m.empty = (m.a1 == 0 && m.a3 == 0 && m.a4 == 0 && m.vn == 0 &&
             m.a5 == 0 && m.a6 == 0 && m.a7 == 0 && m.a8 == 0 &&
             m.a9 == 0 && m.a10 == 0 && m.a11 == 0 && m.a12 == 0 &&
             m.a13 == 0 && m.a14 == 0 && m.a15 == 0 && m.a16 == 0 &&
             m.a17 == 0 && m.a18 == 0 && m.ex9 == 0);
  // Test judgement (protocol-v0.1.md sec. 5): A1=0 is the test
  // message type, A4=13/113 are test hazard types and Japan
  // A11=126/136 are test instructions.  The protocol states no
  // precedence for a conflicting frame (e.g. A1=1 alert carrying
  // a test instruction), so any test marker keeps [[TEST]]: a
  // test instruction must never go out as a real alert.  The
  // reason is recorded for the log.
  {
    const bool by_a1 = (m.a1 == 0);
    const bool by_a4 = (m.a4 == 13 || m.a4 == 113);
    const bool by_a11 =
        (m.a2 == 111 && (m.a11 == 126 || m.a11 == 136));
    m.test = by_a1 || by_a4 || by_a11;
    m.test_reason =
        by_a1 && by_a4 && by_a11 ? "A1=0,A4-test,A11-test"
        : by_a1 && by_a4         ? "A1=0,A4-test"
        : by_a1 && by_a11        ? "A1=0,A11-test"
        : by_a4 && by_a11        ? "A4-test,A11-test"
        : by_a1                  ? "A1=0"
        : by_a4                  ? "A4-test"
        : by_a11                 ? "A11-test"
                                 : "";
  }
  return true;
}

// ------------------------------------------------------- exact dedup keys
// Identical masking to DcReportManagerTx makeMt43Key / makeMt44Key, so the
// receiver and Lite agree on what "the same report retransmitted" means.
// MT43: content bits except the per-transmission counter (bits 222-225).
// MT44: MT + CAMF..EM, SD excluded (SDMT=1 status form must not re-fire).
struct ExactKey {
  std::array<uint8_t, 28> bytes{};
  bool operator==(const ExactKey& o) const { return bytes == o.bytes; }
};
inline ExactKey exactKey(const Frame& f) {
  ExactKey k;
  k.bytes.fill(0);
  if (f.mt == 43) {
    std::memcpy(k.bytes.data(), f.raw.data() + 1, 27);
    k.bytes[26] &= 0xFC;
    k.bytes[27] = 0;
  } else {  // 44 (and anything else: same masking is harmless)
    std::memcpy(k.bytes.data(), f.raw.data() + 1, 27);
    k.bytes[0] &= 0xFC;
    k.bytes[1] = 0;
    k.bytes[26] &= 0xF0;
  }
  return k;
}

inline uint32_t mt43ExpirySec(int dc) {  // same windows as the receiver
  switch (dc) {
    case 1: return 300;
    case 2: case 3: return 7200;
    case 12: return 10800;
    default: return 86400;
  }
}

// Escape for state-file lines (tab-separated): % \t \n \r only.
inline std::string stateEscape(const std::string& s) {
  std::string o;
  for (char c : s) {
    if (c == '%') o += "%25";
    else if (c == '\t') o += "%09";
    else if (c == '\n') o += "%0A";
    else if (c == '\r') o += "%0D";
    else o += c;
  }
  return o;
}
inline std::string stateUnescape(const std::string& s) {
  std::string o;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '%' && i + 2 < s.size()) {
      std::string h = s.substr(i + 1, 2);
      if (h == "25") { o += '%'; i += 2; continue; }
      if (h == "09") { o += '\t'; i += 2; continue; }
      if (h == "0A") { o += '\n'; i += 2; continue; }
      if (h == "0D") { o += '\r'; i += 2; continue; }
    }
    o += s[i];
  }
  return o;
}
inline std::vector<std::string> stateSplit(const std::string& line) {
  std::vector<std::string> out; size_t b = 0;
  while (true) {
    size_t t = line.find('\t', b);
    if (t == std::string::npos) { out.push_back(line.substr(b)); break; }
    out.push_back(line.substr(b, t - b)); b = t + 1;
  }
  return out;
}

class ExactDedup {
 public:
  // true = first sighting (emit), false = retransmission within window.
  // Subject-aware: a different report for the same subject (level or
  // scale change) evicts the subject's older exact entries, so a later
  // return to the previous level is a change that emits, not a
  // retransmission (YNGMT 2026-12-13: downgrade must flow).
  bool firstSighting(const Frame& f, int64_t nowSec,
                     const std::string& subject = "") {
    ExactKey k = exactKey(f);
    uint32_t window = (f.mt == 43) ? mt43ExpirySec(gi(f.raw, 17, 4)) : 86400;
    for (auto& e : ring_) {
      if (e.used && e.key == k && nowSec - e.firstSec <= window) {
        e.lastSec = nowSec;
        return false;
      }
    }
    if (!subject.empty()) {
      for (auto& e : ring_)
        if (e.used && e.subject == subject) e.used = false;
    }
    ring_[next_] = {k, subject, nowSec, nowSec, true};
    next_ = (next_ + 1) % kCapacity;
    return true;
  }
  // Forget one frame's entry (queue-drop rollback: the frame
  // was recorded as sent but never entered the send queue, so a
  // later repeat must emit, not read as a retransmission).
  void forget(const Frame& f) {
    ExactKey k = exactKey(f);
    for (auto& e : ring_)
      if (e.used && e.key == k) e.used = false;
  }
  // Persistent sent-state (2026-12-17, YNGMT: marine burst on
  // every reboot is dangerous).  One line per entry.
  std::string serializeState() const {
    std::string o;
    char buf[32];
    for (const auto& e : ring_) {
      if (!e.used) continue;
      o += "X\t";
      for (uint8_t b : e.key.bytes) {
        std::snprintf(buf, sizeof(buf), "%02x", b); o += buf;
      }
      o += "\t" + stateEscape(e.subject);
      std::snprintf(buf, sizeof(buf), "\t%lld\t%lld\n",
                    (long long)e.firstSec, (long long)e.lastSec);
      o += buf;
    }
    return o;
  }
  int restoreStateLine(const std::vector<std::string>& f) {
    if (f.size() != 5 || f[0] != "X" || f[1].size() != 56) return 0;
    Entry e; e.used = true;
    for (size_t i = 0; i < 28; ++i) {
      unsigned v = 0;
      if (std::sscanf(f[1].c_str() + 2 * i, "%2x", &v) != 1) return 0;
      e.key.bytes[i] = static_cast<uint8_t>(v);
    }
    e.subject = stateUnescape(f[2]);
    e.firstSec = std::atoll(f[3].c_str());
    e.lastSec = std::atoll(f[4].c_str());
    ring_[next_] = e; next_ = (next_ + 1) % kCapacity;
    return 1;
  }
 private:
  static constexpr size_t kCapacity = 64;
  struct Entry {
    ExactKey key;
    std::string subject;
    int64_t firstSec = 0, lastSec = 0;
    bool used = false;
  };
  std::array<Entry, kCapacity> ring_{};
  size_t next_ = 0;
};

// ------------------------------------------- cross-source first-arrival
// MT43 has no EventID, so satellite vs network cannot be joined by ID.
// The content key is category + event/announcement time + target + scale,
// per dcr-to-jpeq-mapping-v0.1.md.  The network side must build the same
// key from its structured payload; where it cannot, it passes an empty key
// and only exact dedup applies (documented limitation, never a guess).
enum class Source { kSatellite, kNetwork };
enum class Decision { kEmit, kSuppressDuplicate, kEmitUpdate };

inline std::string contentKey(const Mt43& m) {
  char buf[96];
  auto at = [&] {
    return std::to_string(m.atMo) + "/" + std::to_string(m.atD) + " " +
           std::to_string(m.atH) + ":" + std::to_string(m.atMi);
  };
  switch (m.dc) {
    case 1:  // EEW: origin + epicenter + magnitude/intensity scale.
             // A follow-up report with changed scale is a different key
             // and therefore emits; cancellation handled by isUpdate().
      std::snprintf(buf, sizeof(buf), "dc1|%d/%d:%d|ep%d|ma%d|ul%d",
                    m.otD, m.otH, m.otM, m.ep, m.ma, m.ul);
      return buf;
    case 2:
      std::snprintf(buf, sizeof(buf), "dc2|%d/%d:%d|ep%d|ma%d",
                    m.otD, m.otH, m.otM, m.ep, m.ma);
      return buf;
    case 3: {
      int best = 0; int64_t pl = 0;
      for (auto& s : m.sites) if (s.a > best) { best = s.a; pl = s.pl; }
      std::snprintf(buf, sizeof(buf), "dc3|%d/%d:%d|es%d|pl%lld",
                    m.otD, m.otH, m.otM, best, (long long)pl);
      return buf;
    }
    case 4: return "dc4|" + at() + "|is" + std::to_string(m.is);
    case 5: {
      std::string s = "dc5|" + at() + "|dw" + std::to_string(m.dw);
      for (auto& site : m.sites) s += "|pl" + std::to_string(site.pl);
      return s;
    }
    case 6: {
      std::string s = "dc6|" + at() + "|tp" + std::to_string(m.tp);
      for (auto& site : m.sites) s += "|pl" + std::to_string(site.pl);
      return s;
    }
    case 8:
      std::snprintf(buf, sizeof(buf), "dc8|vo%d|%d/%d:%d|dw%d",
                    m.vo, m.tdD, m.tdH, m.tdM, m.dw);
      return buf;
    case 9:
      std::snprintf(buf, sizeof(buf), "dc9|vo%d|%d/%d:%d|dw%d",
                    m.vo, m.tdD, m.tdH, m.tdM, m.dw);
      return buf;
    case 10: {
      std::string s = "dc10|" + at() + "|ar" + std::to_string(m.ar);
      for (auto& site : m.sites)
        s += "|ww" + std::to_string(site.a) + ":" + std::to_string(site.pl);
      return s;
    }
    case 11: {
      std::string s = "dc11|" + at();
      for (auto& site : m.sites)
        s += "|lv" + std::to_string(site.a) + ":" + std::to_string(site.pl);
      return s;
    }
    case 12:  // Du distinguishes forecast steps sharing Bt/Dt
      std::snprintf(buf, sizeof(buf), "dc12|tn%d|dt%d|du%d|%d/%d:%d",
                    m.tn, m.dt, m.du, m.btD, m.btH, m.btM);
      return buf;
    case 14: {
      std::string s = "dc14|" + at();
      for (auto& site : m.sites)
        s += "|dw" + std::to_string(site.a) + ":" + std::to_string(site.pl);
      return s;
    }
    default: return "";
  }
}

// Subject key: the thing whose level/scale can change.  The arbiter
// compares the content key against the LAST emitted content for the
// same subject, so an upgrade or downgrade back to a previously seen
// level still emits (YNGMT 2026-12-13: downgrade is information, not
// a duplicate), while an unchanged repeat is suppressed.
inline std::string subjectKey(const Mt43& m) {
  char buf[96];
  switch (m.dc) {
    case 1: case 2: case 3:
      std::snprintf(buf, sizeof(buf), "dc%d|%d/%d:%d|ep%d", m.dc,
                    m.otD, m.otH, m.otM, m.ep);
      return buf;
    case 4: return "dc4";
    case 5: return "dc5";
    case 6: return "dc6";
    case 8: case 9:
      std::snprintf(buf, sizeof(buf), "dc%d|vo%d", m.dc, m.vo);
      return buf;
    case 10: {
      std::string s = "dc10|ar" + std::to_string(m.ar);
      for (auto& site : m.sites) s += "|pl" + std::to_string(site.pl);
      return s;
    }
    case 11: {
      std::string s = "dc11";
      for (auto& site : m.sites) s += "|pl" + std::to_string(site.pl);
      return s;
    }
    case 12:
      std::snprintf(buf, sizeof(buf), "dc12|tn%d", m.tn);
      return buf;
    case 14: {
      std::string s = "dc14";
      for (auto& site : m.sites) s += "|pl" + std::to_string(site.pl);
      return s;
    }
    default: return "";
  }
}

// MT44 subject identity: the alert whose content can change
// (IS-QZSS-DCX-004 A2+A3+A4, +EX1 municipality for L-ALERT /
// local government).  The arbiter compares content keys within
// one subject, so this stays narrow.
inline std::string subjectKey(const Mt44& m) {
  char buf[96];
  if (m.a2 == 111 && (m.a3 == 1 || m.a3 == 4))
    std::snprintf(buf, sizeof(buf), "mt44|%d|%d|%d|ex1=%d", m.a2, m.a3, m.a4, m.ex1);
  else
    std::snprintf(buf, sizeof(buf), "mt44|%d|%d|%d", m.a2, m.a3, m.a4);
  return buf;
}

// MT44 content key: every CAMF/EM field that can change the
// rendered report.  The previous A2+A3+A4(+EX1) key silently
// discarded severity (A5), instruction (A11), target area
// (EX9/EX11) and onset (A7) changes as duplicates
// (2026-12-22 audit).  SDMT/SDM (transmission status churn)
// are the only fields left out; Vn is included because it
// changes the rendered prefix.  EX1..EX11 overlap in the EM
// bits by interpretation; including all of them is redundant
// but deterministic, so any EM bit change changes the key.
inline std::string contentKey(const Mt44& m) {
  char buf[384];
  std::snprintf(
      buf, sizeof(buf),
      "mt44|a1=%d|a2=%d|a3=%d|a4=%d|a5=%d|a6=%d|a7=%d|a8=%d|"
      "a9=%d|a10=%d|a11=%d|a12=%d|a13=%d|a14=%d|a15=%d|a16=%d|"
      "a17=%d|a18=%d|ex1=%d|ex2=%d|ex3=%d|ex4=%d|ex5=%d|ex6=%d|"
      "ex7=%d|ex8=%d|ex9=%llu|vn=%d",
      m.a1, m.a2, m.a3, m.a4, m.a5, m.a6, m.a7, m.a8, m.a9,
      m.a10, m.a11, m.a12, m.a13, m.a14, m.a15, m.a16, m.a17,
      m.a18, m.ex1, m.ex2, m.ex3, m.ex4, m.ex5, m.ex6, m.ex7,
      m.ex8, static_cast<unsigned long long>(m.ex9), m.vn);
  std::string key = buf;
  key += "|ex11=";
  char hex[4];
  for (uint8_t b : m.ex11) {
    std::snprintf(hex, sizeof(hex), "%02x", b);
    key += hex;
  }
  return key;
}

// Categories with no (or no equivalent) network path in JPEQ: the satellite
// copy is authoritative and always emits; a network copy of the same
// content key arriving later is the duplicate.  EEW (Dc1) is explicitly
// first-arrival-wins in both directions.
inline bool satellitePrimary(int dc) {
  return dc == 4 || dc == 6 || dc == 8 || dc == 9 || dc == 14;
}

class Arbiter {
 public:
  // isUpdate: It=1 correction / It=2 cancellation (MT43), A1=2/3 (MT44),
  // or a level change the caller detected.  Updates always emit.
  //
  // Subject-aware form: suppression compares against the last emitted
  // content for the same subject, so upgrade/downgrade (including a
  // return to a previously seen level) emits, while an unchanged
  // repeat from either path is a duplicate.  First arrival wins.
  Decision offer(Source src, int dc, const std::string& subject,
                 const std::string& key, bool isUpdate, int64_t nowSec) {
    if (key.empty()) return Decision::kEmit;  // cannot join: never suppress
    const std::string& subj = subject.empty() ? key : subject;
    for (auto& e : ring_) {
      if (!e.used || e.subject != subj) continue;
      if (nowSec - e.lastSec > kWindowSec) break;  // stale: treat as new
      if (isUpdate) {
        e.key = key; e.src = src; e.lastSec = nowSec;
        return Decision::kEmitUpdate;
      }
      if (e.key != key) {  // level/scale change: upgrade or downgrade
        e.key = key; e.src = src; e.lastSec = nowSec;
        return Decision::kEmit;
      }
      // Same content as last emitted for this subject: duplicate,
      // unless the authoritative satellite copy has not gone out yet.
      e.lastSec = nowSec;  // repeats keep the entry alive
      if (src == Source::kSatellite && satellitePrimary(dc) &&
          e.src == Source::kNetwork) {
        e.src = Source::kSatellite;
        return Decision::kEmit;
      }
      return Decision::kSuppressDuplicate;
    }
    remember(subj, key, src, nowSec);
    return isUpdate ? Decision::kEmitUpdate : Decision::kEmit;
  }

  // Legacy form: subject = content key (exact-content dedup only).
  Decision offer(Source src, int dc, const std::string& key, bool isUpdate,
                 int64_t nowSec) {
    return offer(src, dc, key, key, isUpdate, nowSec);
  }
  // Forget one subject (queue-drop rollback, as ExactDedup).
  void forget(const std::string& subject) {
    for (auto& e : ring_)
      if (e.used && e.subject == subject) e.used = false;
  }
  std::string serializeState() const {
    std::string o; char buf[32];
    for (const auto& e : ring_) {
      if (!e.used) continue;
      o += "A\t" + stateEscape(e.subject) + "\t" + stateEscape(e.key);
      std::snprintf(buf, sizeof(buf), "\t%d\t%lld\n",
                    e.src == Source::kNetwork ? 1 : 0,
                    (long long)e.lastSec);
      o += buf;
    }
    return o;
  }
  int restoreStateLine(const std::vector<std::string>& f) {
    if (f.size() != 5 || f[0] != "A") return 0;
    remember(stateUnescape(f[1]), stateUnescape(f[2]),
             f[3] == "1" ? Source::kNetwork : Source::kSatellite,
             std::atoll(f[4].c_str()));
    return 1;
  }
 private:
  static constexpr int64_t kWindowSec = 86400;
  static constexpr size_t kCapacity = 128;
  struct Entry {
    std::string subject, key;
    Source src = Source::kSatellite;
    int64_t lastSec = 0;
    bool used = false;
  };
  void remember(const std::string& subject, const std::string& key,
                Source src, int64_t now) {
    for (auto& e : ring_) {
      if (e.used && e.subject == subject) {
        e.key = key; e.src = src; e.lastSec = now;
        return;
      }
    }
    ring_[next_] = {subject, key, src, now, true};
    next_ = (next_ + 1) % kCapacity;
  }
  std::array<Entry, kCapacity> ring_{};
  size_t next_ = 0;
};

// ------------------------------------------------------------ link health
enum class Health { kUnknown, kOk, kDegraded, kDown };
// Thresholds mirror the receiver: frames arrive every ~4 s while tracking;
// 180 s of silence is the receiver's own no-L1S alarm (NO_L1S_MS).
class LinkHealth {
 public:
  void onFrame(int64_t nowSec) { lastFrameSec_ = nowSec; seen_ = true; }
  void onHeartbeat(const Frame& f, int64_t nowSec) {
    lastHeartbeatSec_ = nowSec;
    hbAgeSec_ = f.hbLastFrameAgeSec;
    seen_ = true;
  }
  Health state(int64_t nowSec) const {
    if (!seen_) return Health::kUnknown;
    int64_t silent = nowSec - lastFrameSec_;
    if (lastHeartbeatSec_ > lastFrameSec_)
      silent = (nowSec - lastHeartbeatSec_) + hbAgeSec_;
    if (silent <= 60) return Health::kOk;
    if (silent <= 180) return Health::kDegraded;
    return Health::kDown;  // caller switches to network-only and says so
  }
  bool networkOnly(int64_t nowSec) const { return state(nowSec) == Health::kDown; }
 private:
  bool seen_ = false;
  int64_t lastFrameSec_ = 0, lastHeartbeatSec_ = 0;
  uint32_t hbAgeSec_ = 0;
};

}  // namespace dcr

#pragma once
// spec_from_dcr.hpp -- integration glue (portable C++17, no Arduino).
//
// Maps the decoded satellite fields (spresense-link dcr::Mt43 / dcr::Mt44,
// extracted from the raw 250-bit frame) onto the rendering core's input
// (core jpeq_lite::Spec).  This mapping did not exist in any single stage;
// it is the seam the integration stage owns.
//
// Rules followed here:
//  * One Spec per rendered message.  Categories whose Spec form is
//    single-site (Dc5/Dc6/Dc10/Dc11/Dc14) yield one Spec per non-padding
//    site; Dc8/Dc9 carry the municipality list in one Spec, matching the
//    regression examples.
//  * A field whose encoding is not confirmed by a stage document is NOT
//    guessed into a Spec field.  It is preserved visibly in Spec.extra
//    (rendered for unknown kinds; kept for logging/state otherwise) and
//    listed in INTEGRATION-REPORT-v0.1.md as an open verification item:
//      - Dc10 Ww/Pl/Ar expansion: verified 2026-12-17 against
//        IS-QZSS-DCR-017 Tables 4.1.2-39 (Ar: 1 issued, 2 lifted),
//        4.1.2-40 (Ww sub-category), 4.1.2-41 (Pl forecast office,
//        same codes as network area_code offices) via dcr_dict
//        meta sources and vendored QZQSM dc10*2str tables.
//    Verified against primary sources 2026-12-13 (mapping audit):
//      - Dc1 region bitmap: IS-QZSS-DCR-017 Figure 4.1.2-1 (MSB
//        first, Pl at bits 131-210) + Table 4.1.2-5 (Pl_1..Pl_80) +
//        Table 4.1.2-10 (bit n = region n; 71-79 undefined, 80 =
//        other).  First transmitted Pl bit is Pl_1, so bit i from
//        the Pl start is eew_region code i+1.  Identical to the
//        vendored QZQSM report_dc1() (Pl[0] bit 31-b -> code b+1,
//        Pl[1] -> b+33, Pl[2] bit 15-b -> b+65).
//      - MT44 EX9: IS-QZSS-DCX-004 4.2.4.2.1/4.2.4.2.2, Tables
//        4.2-24/4.2-25, Figures 4.2-7/4.2-8 (see spec_from_mt44).
//      - Dc12 Bt/Dt/Du: IS-QZSS-DCR-017 Table 4.1.2-47 (see case 12).
//  * Times: MT43 fields are UTC.  Spec.time is JST "YYYY/MM/DD HH:MM".
//    The year is resolved from the reception epoch supplied by the
//    caller (the frame itself carries month/day/hour/minute only).
//    Dc1/Dc2/Dc3 use origin time Ot, Dc8/Dc9 use event time Td, the
//    others use announcement time At (protocol-v0.1.md section 4).
//    Dc12 header time is At (report time); Bt/Dt/Du are carried in
//    Spec.base_time/elapsed_hours/reference_time (Table 4.1.2-47).

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#if __has_include("dcr_link.hpp")
#include "dcr_link.hpp"         // host build (-I spresense-link/include)
#else
#include "vendor/dcr_link.hpp"  // Arduino sketch layout (sync_modules.sh)
#endif
#if __has_include("jpeq_lite/render.hpp")
#include "jpeq_lite/render.hpp"
#else
#include "vendor/jpeq_lite/render.hpp"
#endif

namespace jpeq_lite_integration {

// ---- civil date helpers (proleptic Gregorian, Howard Hinnant's algorithms)
inline int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
  y -= m <= 2;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + static_cast<int64_t>(doe) - 719468;
}
inline void civil_from_days(int64_t z, int64_t& y, unsigned& m, unsigned& d) {
  z += 719468;
  const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
  const unsigned doe = static_cast<unsigned>(z - era * 146097);
  const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  y = static_cast<int64_t>(yoe) + era * 400;
  const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const unsigned mp = (5 * doy + 2) / 153;
  d = doy - (153 * mp + 2) / 5 + 1;
  m = mp + (mp < 10 ? 3 : -9);
  y += m <= 2;
}

// Format a UTC month/day/hour/minute as JST, choosing the year (from the
// reception epoch) that puts the instant closest to reception.  This
// resolves month/year rollover the same way QZQSM utc2jst must.
inline std::string jst_string(int month, int day, int hourUtc, int minute,
                              int64_t rxEpochSec) {
  if (month < 1 || month > 12 || day < 1 || day > 31 || hourUtc < 0 ||
      hourUtc > 23 || minute < 0 || minute > 59)
    return std::string();  // caller leaves Spec.time unset -> visible marker
  int64_t rxDays = rxEpochSec / 86400;
  if (rxEpochSec < 0 && rxEpochSec % 86400 != 0) --rxDays;
  int64_t ry; unsigned rm, rd;
  civil_from_days(rxDays, ry, rm, rd);
  int64_t best = 0, bestDiff = INT64_MAX;
  for (int64_t y = ry - 1; y <= ry + 1; ++y) {
    int64_t t = days_from_civil(y, static_cast<unsigned>(month),
                                static_cast<unsigned>(day)) * 86400 +
                hourUtc * 3600 + minute * 60;
    int64_t diff = t > rxEpochSec ? t - rxEpochSec : rxEpochSec - t;
    if (diff < bestDiff) { bestDiff = diff; best = t; }
  }
  int64_t jst = best + 9 * 3600;
  int64_t days = jst / 86400;
  int64_t rem = jst % 86400;
  if (rem < 0) { rem += 86400; --days; }
  int64_t y; unsigned m, d;
  civil_from_days(days, y, m, d);
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%04lld/%02u/%02u %02lld:%02lld",
                (long long)y, m, d, (long long)(rem / 3600),
                (long long)((rem % 3600) / 60));
  return buf;
}

inline std::string hhmm_jst(int hourUtc, int minute) {
  char buf[8];
  std::snprintf(buf, sizeof(buf), "%02d:%02d", (hourUtc + 9) % 24, minute);
  return buf;
}

// Decimal degrees with one decimal, from degree/minute/second fields.
inline std::string dms_string(int deg, int min, int sec) {
  char buf[32];
  double v = deg + min / 60.0 + sec / 3600.0;
  std::snprintf(buf, sizeof(buf), "%.1f", v);
  return buf;
}

inline jpeq_lite::Spec base_spec(const dcr::Mt43& m, int64_t rxEpochSec) {
  jpeq_lite::Spec s;
  s.rc = m.rc;
  s.dc = m.dc;
  s.it = m.it;
  s.vn = m.vn;
  s.test = m.test;
  std::string t = jst_string(m.atMo, m.atD, m.atH, m.atMi, rxEpochSec);
  if (!t.empty()) s.time = t;
  return s;
}

inline void set_origin_time(jpeq_lite::Spec& s, const dcr::Mt43& m,
                            int64_t rxEpochSec) {
  std::string t = jst_string(m.atMo, m.otD, m.otH, m.otM, rxEpochSec);
  if (!t.empty()) s.time = t;
}

// Returns one Spec per message to render.  Empty when the category is
// unknown (Dc7/Dc13/future): the caller logs the raw frame, per
// protocol-v0.1.md section 4 -- unknown categories are never dropped
// silently, but they also have no rendering form yet.
inline std::vector<jpeq_lite::Spec> specs_from_mt43(const dcr::Mt43& m,
                                                    int64_t rxEpochSec) {
  std::vector<jpeq_lite::Spec> out;
  jpeq_lite::Spec s = base_spec(m, rxEpochSec);
  switch (m.dc) {
    case 1: {  // EEW
      set_origin_time(s, m, rxEpochSec);
      s.epicenter = m.ep;
      s.depth_km = m.de;
      s.depth_code = m.de;
      s.magnitude_code = m.ma;
      s.magnitude = m.ma / 10.0;
      s.intensity_upper = m.ul;
      s.assumptive_hypocenter = (m.de == 10 && m.ma == 10);
      // Region bitmap 32+32+16, MSB first: first Pl bit = Pl_1 =
      // eew_region 1 (verified, see header comment).  Bits 71-79
      // have no Table 4.1.2-10 name and render as "(code NN)".
      s.has_regions = true;
      for (int i = 0; i < 80; ++i) {
        uint32_t word = m.plBits[i / 32];
        int bit = 31 - (i % 32);
        if (i >= 64) { word = m.plBits[2]; bit = 15 - (i - 64); }
        if (word & (1u << bit)) s.regions.push_back(i + 1);
      }
      for (int co : m.co)
        if (co != 0) { s.notice = co; break; }
      s.extra["long_period_lower"] = std::to_string(m.lgL);
      s.extra["long_period_upper"] = std::to_string(m.lgU);
      out.push_back(s);
      break;
    }
    case 2: {  // hypocenter
      set_origin_time(s, m, rxEpochSec);
      s.epicenter = m.ep;
      s.depth_km = m.de;
      s.depth_code = m.de;
      s.magnitude_code = m.ma;
      s.magnitude = m.ma / 10.0;
      s.latitude = dms_string(m.latD, m.latM, m.latS);
      s.latitude_hemisphere = m.latNs;
      s.longitude = dms_string(m.lonD, m.lonM, m.lonS);
      s.longitude_hemisphere = m.lonEw;
      out.push_back(s);
      break;
    }
    case 3: {  // intensity: strongest site, as in the reference form
      set_origin_time(s, m, rxEpochSec);
      int best = -1;
      int64_t pl = 0;
      for (const auto& site : m.sites)
        if (site.pl != 0 && site.a > best) { best = site.a; pl = site.pl; }
      if (best >= 0) {
        s.intensity = best;
        s.prefecture = pl;
      }
      out.push_back(s);
      break;
    }
    case 4: {  // Nankai Trough: headline kept as Japanese original
      s.info = m.is;
      s.page = m.pn;
      s.pages = m.pm;
      std::string te(m.te.data());
      while (!te.empty() && (te.back() == '\0' || te.back() == ' '))
        te.pop_back();
      if (!te.empty()) s.headline_ja = te;
      out.push_back(s);
      break;
    }
    case 5:    // tsunami, one Spec per site
    case 6: {  // NW Pacific tsunami, one Spec per site
      if (m.dc == 5) {
        s.warning = m.dw;
        for (int co : m.co)
          if (co != 0) { s.notice = co; break; }
      } else {
        s.potential = m.tp;
      }
      bool any = false;
      for (const auto& site : m.sites) {
        if (site.pl == 0) continue;  // padding
        any = true;
        jpeq_lite::Spec one = s;
        one.region = site.pl;
        one.height = site.d;
        if ((site.b == 31 && site.c == 63) || (site.b == 30 && site.c == 62))
          one.arrival_special =
              std::to_string(site.b) + ":" + std::to_string(site.c);
        else
          one.arrival = hhmm_jst(site.b, site.c);
        one.extra["arrival_day_class"] = std::to_string(site.a);
        out.push_back(one);
      }
      if (!any) out.push_back(s);  // cancellation etc.: still render once
      break;
    }
    case 8:    // volcano
    case 9: {  // ashfall
      std::string t = jst_string(m.atMo, m.tdD, m.tdH, m.tdM, rxEpochSec);
      if (!t.empty()) s.time = t;
      s.volcano = m.vo;
      s.has_municipalities = true;
      int64_t firstPl = 0;
      for (const auto& site : m.sites) {
        if (site.pl == 0) continue;
        if (firstPl == 0) firstPl = site.pl;
        s.municipalities.push_back(site.pl);
        if (m.dc == 9) {  // per-site Ho/Dw2: first site drives the form,
          // the rest are preserved visibly rather than merged silently.
          if (!s.hours) {
            s.hours = site.a;
            s.phenomenon = site.b;
          } else {
            s.extra["ashfall_site_" + std::to_string(site.pl)] =
                "hours=" + std::to_string(site.a) +
                ",phenomenon=" + std::to_string(site.b);
          }
        }
      }
      if (firstPl != 0) s.prefecture = firstPl / 100000;
      if (m.dc == 8) {
        s.warning = m.dw;
        s.extra["ambiguity"] = std::to_string(m.du);
      } else {
        s.type = m.dw;  // Dw1
      }
      out.push_back(s);
      break;
    }
    case 10: {  // weather (Tables 4.1.2-39/40/41, see header)
      bool any = false;
      for (const auto& site : m.sites) {
        if (site.pl == 0) continue;
        any = true;
        jpeq_lite::Spec one = s;
        one.region = site.pl;        // Pl forecast office code
        one.subcategory = site.a;    // Ww sub-category code
        one.state = m.ar;            // Ar: 1 issued, 2 lifted
        // JPEQ level: special warnings Lv.5, record rain and
        // landslide alert Lv.4 (network urgent equivalents),
        // tornado advisory Lv.3; other/unknown carry no level
        // and render visibly without one.
        int ww = site.a;
        if (ww >= 1 && ww <= 7) one.level = 5;
        else if (ww == 21 || ww == 23) one.level = 4;
        else if (ww == 22) one.level = 3;
        if (one.time && one.time->size() >= 5)
          one.since = one.time->substr(one.time->size() - 5);
        out.push_back(one);
      }
      if (!any) out.push_back(s);
      break;
    }
    case 11: {  // flood, one Spec per site
      bool any = false;
      for (const auto& site : m.sites) {
        if (site.pl == 0) continue;
        any = true;
        jpeq_lite::Spec one = s;
        one.level_code = site.a;
        one.region = site.pl;
        out.push_back(one);
      }
      if (!any) out.push_back(s);
      break;
    }
    case 12: {  // typhoon (IS-QZSS-DCR-017 Table 4.1.2-47)
      // At (header, base_spec) = UTC report time.  Bt = UTC
      // reference/base time the information is based on (day/hour/
      // minute only; month from At, as QZQSM utc2jst does), Dt =
      // its type (1 analysis / 2 estimate / 3 forecast), Du =
      // elapsed hours from the analysis.  A forecast step is
      // therefore Bt + Du, not At; all three are rendered.
      s.number = m.tn;
      s.reference_time = m.dt;
      int btMo = m.btD > m.atD ? (m.atMo == 1 ? 12 : m.atMo - 1) : m.atMo;
      std::string bt = jst_string(btMo, m.btD, m.btH, m.btM, rxEpochSec);
      if (!bt.empty()) s.base_time = bt;
      s.elapsed_hours = m.du;
      s.scale = m.sr;
      s.intensity = m.ic;
      s.pressure_hpa = m.pr;
      s.wind_ms = m.w1;  // 0 = unknown, renderer shows "Unknown"
      s.gust_ms = m.w2;
      s.latitude = dms_string(m.latD, m.latM, m.latS);
      s.latitude_hemisphere = m.latNs;
      s.longitude = dms_string(m.lonD, m.lonM, m.lonS);
      s.longitude_hemisphere = m.lonEw;
      // name / movement are not in the bitstream; left unset so the
      // renderer shows its visible missing markers.
      out.push_back(s);
      break;
    }
    case 14: {  // marine, one Spec per site
      bool any = false;
      for (const auto& site : m.sites) {
        if (site.pl == 0) continue;
        any = true;
        jpeq_lite::Spec one = s;
        one.warning = site.a;
        one.region = site.pl;
        out.push_back(one);
      }
      if (!any) out.push_back(s);
      break;
    }
    default:
      break;  // unknown category: no Spec, caller logs raw
  }
  return out;
}

inline jpeq_lite::Spec spec_from_mt44(const dcr::Mt44& m,
                                      int64_t rxEpochSec) {
  jpeq_lite::Spec s;
  s.a1 = m.a1;
  s.country = m.a2;
  s.provider = m.a3;
  s.hazard = m.a4;
  s.severity = m.a5;
  s.onset_code = m.a7;
  s.library_version = m.a10;
  s.instruction = m.a11;
  s.vn = m.vn;
  s.test = m.test;
  // Reference rendering forms by provider (Japan only; overseas and
  // unknown providers keep the generic MT44 form).
  if (m.a2 == 111 && (m.a3 == 2 || m.a3 == 3)) s.kind = "mt44_j_alert";
  else if (m.a2 == 111 && (m.a3 == 1 || m.a3 == 4)) s.kind = "mt44_l_alert";
  // Reception time as the display time (MT44 carries onset as a
  // minute-of-week code, not a wall-clock announcement time).
  int64_t days = rxEpochSec / 86400;
  unsigned mo, d;
  int64_t y;
  civil_from_days(days, y, mo, d);
  int64_t rem = rxEpochSec % 86400;
  if (rem < 0) rem += 86400;
  s.time = jst_string(static_cast<int>(mo), static_cast<int>(d),
                      static_cast<int>(rem / 3600),
                      static_cast<int>((rem % 3600) / 60), rxEpochSec);
  if (m.a2 == 111 && (m.a3 == 1 || m.a3 == 4)) {
    // L-ALERT / local government: EX1 is the standard area code.
    if (m.ex1 != 0) {
      s.has_municipalities = true;
      s.municipalities.push_back(m.ex1);
      s.prefecture = m.ex1 / 1000;  // standard code: prefecture = top 2
    }
    s.extra["ex2"] = std::to_string(m.ex2);
    s.extra["ex7"] = std::to_string(m.ex7);
  } else if (m.a2 == 111 && (m.a3 == 2 || m.a3 == 3)) {
    // J-ALERT target list, IS-QZSS-DCX-004 4.2.4.2.1/4.2.4.2.2:
    // EX8=0: EX9 = 47-bit prefecture code in its first 47 bits
    //   (Figure 4.2-7; last 17 bits reserved), Table 4.2-25:
    //   prefecture n (1=Hokkaido .. 47=Okinawa, dcx_prefecture
    //   key n) is bit n-1 of that 47-bit value (Hokkaido = LSB,
    //   Okinawa = MSB; example ...0000111 = Hokkaido/Aomori/Iwate).
    // EX8=1: EX9 = four 16-bit municipality codes in order
    //   (Figure 4.2-8), each the JIS X 0402 code without its
    //   check digit (4.2.4.1.1), i.e. dictionary
    //   municipality.standard_area_code; 0 = unspecified slot.
    //   Prefectures are also derived (code/1000, unique, in
    //   order) for the J-ALERT prefecture line; the renderer
    //   additionally lists the municipalities themselves.
    if (m.ex8 == 0) {
      uint64_t code47 = m.ex9 >> 17;
      s.has_prefectures = true;
      for (int n = 1; n <= 47; ++n)
        if (code47 & (uint64_t(1) << (n - 1))) s.prefectures.push_back(n);
      if (m.ex9 & 0x1FFFFu)  // reserved bits set: keep visible
        s.extra["ex9_reserved"] =
            std::to_string(m.ex9 & 0x1FFFFu);
    } else {
      s.has_municipalities = true;
      s.has_prefectures = true;
      for (int i = 0; i < 4; ++i) {
        int64_t code = static_cast<int64_t>(
            (m.ex9 >> (48 - 16 * i)) & 0xFFFFu);
        if (code == 0) continue;
        s.municipalities.push_back(code);
        int64_t pref = code / 1000;
        bool seen = false;
        for (int64_t p : s.prefectures) seen = seen || p == pref;
        if (!seen && pref >= 1 && pref <= 47)
          s.prefectures.push_back(pref);
      }
    }
  } else {
    s.ex11 = true;  // overseas / undefined EM: renderer marks omission
  }
  return s;
}

}  // namespace jpeq_lite_integration

// host_test.cpp -- combined link + end-to-end test for JPEQ Lite.
//
// Links every portable stage module into ONE binary (core render/dict,
// net EEW/weather/queue/health, spresense-link parser/dedup/arbiter,
// ota manifest/sha256/health/log/latency) plus the integration glue
// (pipeline.hpp, spec_from_dcr.hpp), proving there are no symbol
// collisions (note jpeq_lite::Backoff vs jpeqlite::Backoff) and that a
// synthetic satellite frame flows frame -> dedup -> arbiter -> Spec ->
// render -> guard -> split -> priority queue.
//
// Build & run: firmware/run_host_test.sh
// Arguments: <dcr_dict.bin> <jpeq_dict.bin>

#include <cmath>
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

#include "dcr_link.hpp"
#include "jpeq_lite/dictionary.hpp"
#include "jpeq_lite/eew.h"
#include "jpeq_lite/health.h"
#include "jpeq_lite/render.hpp"
#include "jpeq_lite/send_queue.h"
#include "jpeq_lite/weather_state.h"
#include "jpeqlite/health.hpp"
#include "jpeqlite/latency_stats.hpp"
#include "jpeqlite/log_ring.hpp"
#include "jpeqlite/manifest.hpp"
#include "jpeqlite/sha256.hpp"
#include "pipeline.hpp"
#include "display/display_power.hpp"
#include "display/settings_ui.hpp"
#include "spec_from_dcr.hpp"
#include "test_all.hpp"

static int g_pass = 0, g_fail = 0;
#define CHECK(cond)                                                     \
  do {                                                                  \
    if (cond) { ++g_pass; } else {                                      \
      ++g_fail;                                                         \
      std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);       \
    }                                                                   \
  } while (0)

static std::vector<uint8_t> read_file(const char* path) {
  std::ifstream in(path, std::ios::binary);
  return std::vector<uint8_t>(std::istreambuf_iterator<char>(in),
                              std::istreambuf_iterator<char>());
}

// Synthetic 250-bit message builder (MSB first), same shape as the
// spresense-link host tests.
struct Builder {
  std::array<uint8_t, 32> b{};
  Builder& put(int start, int width, uint64_t v) {
    for (int i = 0; i < width; ++i)
      if ((v >> (width - 1 - i)) & 1u)
        b[(start + i) / 8] |= static_cast<uint8_t>(0x80 >> ((start + i) % 8));
    return *this;
  }
  std::string hex63() const {
    static const char* H = "0123456789ABCDEF";
    std::string s;
    for (int i = 0; i < 31; ++i) { s += H[b[i] >> 4]; s += H[b[i] & 15]; }
    s += H[(b[31] >> 4) & 0xC];
    return s;
  }
};

static std::string dcr1_line(const Builder& bd, int mt, uint32_t seq,
                             int64_t epoch, int svid, uint32_t flags) {
  char head[96];
  std::snprintf(head, sizeof(head), "DCR1,1,%u,%lld,%d,%d,%X,", seq,
                (long long)epoch, svid, mt, flags);
  std::string body = std::string(head) + bd.hex63();
  char cs[8];
  std::snprintf(cs, sizeof(cs), "*%04X",
                dcr::crc16Ccitt(body.data(), body.size()));
  return "$" + body + cs;
}

static Builder mt43(int rc, int dc, int mo, int d, int h, int mi, int it) {
  Builder bd;
  bd.put(0, 8, 0x9A).put(8, 6, 43).put(14, 3, rc).put(17, 4, dc)
    .put(21, 4, mo).put(25, 5, d).put(30, 5, h).put(35, 6, mi)
    .put(41, 2, it).put(214, 6, 1);
  return bd;
}

int main(int argc, char** argv) {
  if (argc < 3) {
    std::printf("usage: host_test <dcr_dict.bin> <jpeq_dict.bin>\n");
    return 2;
  }
  using namespace jpeq_lite_integration;
  const int64_t kEpoch =
      days_from_civil(2026, 12, 8) * 86400 + 5 * 3600 + 10 * 60;  // UTC

  // ---- dictionaries load with the reconciled entry counts
  auto dcr_bytes = read_file(argv[1]);
  auto jpeq_bytes = read_file(argv[2]);
  jpeq_lite::Dictionary dcr_dict, jpeq_dict;
  std::string err;
  CHECK(dcr_dict.load(dcr_bytes.data(), dcr_bytes.size(), true, &err));
  CHECK(jpeq_dict.load(jpeq_bytes.data(), jpeq_bytes.size(), true, &err));
  CHECK(dcr_dict.entry_count() == 5104);
  CHECK(jpeq_dict.entry_count() == 5485);
  CHECK(dcr_bytes.size() == 420706);  // core/data/manifest.json
  CHECK(jpeq_bytes.size() == 464599);  // core/data/manifest.json

  // ---- JST conversion incl. year rollover
  CHECK(jst_string(12, 8, 5, 10, kEpoch) == "2026/12/08 14:10");
  int64_t new_year_rx = days_from_civil(2026, 12, 31) * 86400 + 16 * 3600;
  CHECK(jst_string(12, 31, 16, 0, new_year_rx) == "2027/01/01 01:00");

  Pipeline pipe(&dcr_dict);

  // ---- Aso volcano Dc8 (2026-12-08 14:10 JST regression example)
  Builder aso = mt43(2, 8, 12, 8, 5, 10, 0);
  aso.put(50, 3, 0).put(53, 5, 8).put(58, 5, 5).put(63, 6, 10)
     .put(69, 7, 52).put(76, 12, 503)
     .put(88, 23, 4321400).put(111, 23, 4342800).put(134, 23, 4343300);
  dcr::Frame f;
  CHECK(dcr::parseLine(dcr1_line(aso, 43, 1, kEpoch, 56, 0), f));
  CHECK(pipe.offer_satellite_frame(f, kEpoch) == OfferResult::kQueued);
  auto item = pipe.pop();
  CHECK(item.has_value());
  if (item) {
    std::printf("  volcano: %s\n", item->text.c_str());
    CHECK(item->text.find("[[VOLCANO WR]]") != std::string::npos);
    CHECK(item->text.find("2026/12/08 14:10") != std::string::npos);
    CHECK(item->text.find("Aso") != std::string::npos);
    // Source tag at end of first line (YNGMT 2026-12-14;
    // form " [DCR]", no delimiter, corrected 04:12).
    CHECK(item->text.size() >= 6 &&
          item->text.compare(item->text.size() - 6, 6, " [DCR]") == 0);
    CHECK(!jpeq_lite::contains_japanese(item->text));
    CHECK(item->priority == jpeq_lite::priority::kVolcano);
    // Per-telegram trace: id minted, queue stamp = offer time.
    CHECK(item->tg_id != 0);
    CHECK(item->tg_id == pipe.last_tg_id());
    CHECK(item->queued_epoch_sec == kEpoch);
  }
  while (pipe.pop()) {}  // volcano body line
  // Retransmission of the identical frame is suppressed exactly once.
  CHECK(pipe.offer_satellite_frame(f, kEpoch + 4) ==
        OfferResult::kSuppressedExactDup);
  CHECK(pipe.queue_size() == 0);

  // ---- EEW Dc1, then its cancellation quoting the previous summary
  Builder eew = mt43(1, 1, 12, 8, 5, 10, 0);
  eew.put(53, 9, 201)                                   // notice Co[0]
     .put(80, 5, 8).put(85, 5, 5).put(90, 6, 9)         // origin 05:09 UTC
     .put(96, 9, 40).put(105, 7, 65).put(112, 10, 906)  // D40 M6.5 epi906
     .put(122, 4, 0).put(126, 4, 7);                    // upper intensity 5+
  eew.put(130 + 56, 1, 1).put(130 + 57, 1, 1);          // region bitmap bits
  CHECK(dcr::parseLine(dcr1_line(eew, 43, 2, kEpoch, 56, 0), f));
  CHECK(pipe.offer_satellite_frame(f, kEpoch) == OfferResult::kQueued);
  item = pipe.pop();
  CHECK(item.has_value() && item->priority == jpeq_lite::priority::kUrgent);
  if (item) {
    std::printf("  eew: %s\n", item->text.c_str());
    CHECK(item->text.rfind("[EEW] 2026/12/08 14:09 | ", 0) == 0);
    CHECK(item->text.find("M:6.5") != std::string::npos);
    CHECK(item->text.find("I:5+") != std::string::npos);
    CHECK(item->text.find("D:40km") != std::string::npos);
  }
  while (pipe.pop()) {}  // notice line etc.
  Builder cancel = mt43(1, 1, 12, 8, 5, 12, 2);
  cancel.put(80, 5, 8).put(85, 5, 5).put(90, 6, 9)
        .put(96, 9, 40).put(105, 7, 65).put(112, 10, 906)
        .put(126, 4, 7);
  CHECK(dcr::parseLine(dcr1_line(cancel, 43, 3, kEpoch + 120, 56, 0), f));
  CHECK(pipe.offer_satellite_frame(f, kEpoch + 120) == OfferResult::kQueued);
  item = pipe.pop();
  CHECK(item.has_value());
  if (item) {
    std::printf("  eew cancel: %s\n", item->text.c_str());
    CHECK(item->text.find("<CANCELLED>") != std::string::npos);
    CHECK(item->text.find("M:6.5") != std::string::npos);  // previous quoted
  }

  // ---- intensity thresholds (2026-12-17, YNGMT): EEW from
  // predicted intensity 3, normal EQ from intensity 1.
  {
    Pipeline tpipe2(&dcr_dict);
    auto eew_frame = [&](int ul, int minute) {
      Builder b = mt43(1, 1, 12, 8, 6, minute, 0);
      b.put(80, 5, 8).put(85, 5, 5).put(90, 6, minute)
       .put(96, 9, 40).put(105, 7, 65).put(112, 10, 906)
       .put(122, 4, 0).put(126, 4, ul);
      b.put(130 + 56, 1, 1);
      dcr::Frame fr;
      CHECK(dcr::parseLine(dcr1_line(b, 43, 10 + minute, kEpoch, 56, 0),
                           fr));
      return fr;
    };
    // ul=3 is predicted intensity 2: below EEW >= 3, not queued.
    CHECK(tpipe2.offer_satellite_frame(eew_frame(3, 1), kEpoch) ==
          OfferResult::kBelowThreshold);
    CHECK(tpipe2.queue_size() == 0);
    // ul=4 is predicted intensity 3: queued.
    CHECK(tpipe2.offer_satellite_frame(eew_frame(4, 2), kEpoch) ==
          OfferResult::kQueued);
    while (tpipe2.pop()) {}
    // Dc3 es=1 ("<4", intensity >= 1): normal EQ queued.
    Builder dc3 = mt43(2, 3, 12, 8, 6, 3, 0);
    dc3.put(50, 3, 0).put(53, 5, 8).put(58, 5, 5).put(63, 6, 3);
    dc3.put(69, 3, 1).put(72, 6, 1);  // es=1, prefecture 1
    dcr::Frame fr3;
    CHECK(dcr::parseLine(dcr1_line(dc3, 43, 20, kEpoch, 56, 0), fr3));
    CHECK(tpipe2.offer_satellite_frame(fr3, kEpoch) ==
          OfferResult::kQueued);
    while (tpipe2.pop()) {}
  }

  // ---- marine all-send default + settings logic (2026-12-17)
  {
    Pipeline mpipe(&dcr_dict);
    auto marine = [&](int dw, int region, int minute, uint32_t seq) {
      Builder bd = mt43(1, 14, 12, 8, 7, minute, 0);
      bd.put(53, 5, dw).put(58, 14, region);
      dcr::Frame fr;
      CHECK(dcr::parseLine(dcr1_line(bd, 43, seq, kEpoch, 56, 0), fr));
      return fr;
    };
    // Default: Lv.1 wind (20) and dense fog (11) both sent.
    CHECK(mpipe.offer_satellite_frame(marine(20, 100, 1, 301),
                                      kEpoch) ==
          OfferResult::kBuffered);
    mpipe.flush_marine(kEpoch, true);
    while (mpipe.pop()) {}
    CHECK(mpipe.offer_satellite_frame(marine(11, 101, 2, 302),
                                      kEpoch) ==
          OfferResult::kBuffered);
    mpipe.flush_marine(kEpoch, true);
    while (mpipe.pop()) {}
    // Raised threshold Lv.2: Lv.1 suppressed, Lv.2 sent,
    // downgrade Lv.2->Lv.1 notified once, marine off suppresses.
    auto cfg = jpeq_lite::runtime_config::defaults();
    cfg.marine_min_level = 2;
    mpipe.set_runtime_config(cfg);
    CHECK(mpipe.offer_satellite_frame(marine(20, 102, 3, 303),
                                      kEpoch) ==
          OfferResult::kBelowThreshold);
    CHECK(mpipe.offer_satellite_frame(marine(21, 102, 4, 304),
                                      kEpoch) ==
          OfferResult::kBuffered);
    mpipe.flush_marine(kEpoch, true);
    while (mpipe.pop()) {}
    CHECK(mpipe.offer_satellite_frame(marine(20, 102, 5, 305),
                                      kEpoch) ==
          OfferResult::kBuffered);
    mpipe.flush_marine(kEpoch, true);
    while (mpipe.pop()) {}
    cfg.enable_marine = false;
    mpipe.set_runtime_config(cfg);
    CHECK(mpipe.offer_satellite_frame(marine(22, 103, 6, 306),
                                      kEpoch) ==
          OfferResult::kBelowThreshold);
    cfg.enable_marine = true;
    cfg.enable_satellite = false;
    mpipe.set_runtime_config(cfg);
    CHECK(mpipe.offer_satellite_frame(marine(22, 104, 7, 307),
                                      kEpoch) ==
          OfferResult::kDisabled);
    // Reboot simulation (2026-12-17): serialize sent-state,
    // restore into a fresh pipeline; unchanged marine is DUP,
    // a level change and a lift still send.
    {
      Pipeline before(&dcr_dict);
      CHECK(before.offer_satellite_frame(marine(21, 200, 10, 401),
                                         kEpoch) ==
            OfferResult::kBuffered);
      before.flush_marine(kEpoch, true);
      while (before.pop()) {}
      CHECK(before.offer_satellite_frame(marine(11, 201, 11, 402),
                                         kEpoch) ==
            OfferResult::kBuffered);
      before.flush_marine(kEpoch, true);
      while (before.pop()) {}
      std::string state = before.serialize_state();
      Pipeline after(&dcr_dict);
      CHECK(after.restore_state(state) > 0);
      // Unchanged gale + fog after reboot: suppressed, no burst.
      CHECK(after.offer_satellite_frame(marine(21, 200, 12, 403),
                                        kEpoch + 600) ==
            OfferResult::kSuppressedArbiter);
      CHECK(after.queue_size() == 0);
      CHECK(after.offer_satellite_frame(marine(11, 201, 13, 404),
                                        kEpoch + 600) ==
            OfferResult::kSuppressedArbiter);
      // Upgrade Lv.2->Lv.3 sends; lift of known warning sends;
      // repeat lift does not.
      CHECK(after.offer_satellite_frame(marine(22, 200, 14, 405),
                                        kEpoch + 660) ==
            OfferResult::kBuffered);
      after.flush_marine(kEpoch + 900, true);
      while (after.pop()) {}
      CHECK(after.offer_satellite_frame(marine(0, 200, 15, 406),
                                        kEpoch + 720) ==
            OfferResult::kBuffered);
      after.flush_marine(kEpoch + 900, true);
      while (after.pop()) {}
      CHECK(after.offer_satellite_frame(marine(0, 200, 16, 407),
                                        kEpoch + 780) ==
            OfferResult::kSuppressedArbiter);
    }
    // Marine aggregation (2026-12-24, YNGMT): Dc14 frames of
    // one announcement are held a fixed 120 s and grouped by
    // kind across frames; nothing queues before the deadline.
    {
      Pipeline gpipe(&dcr_dict);
      auto marine_multi = [&](int minute, uint32_t seq,
                              std::vector<std::pair<int, int>> sites) {
        Builder bd = mt43(1, 14, 12, 8, 7, minute, 0);
        for (size_t i = 0; i < sites.size(); ++i) {
          bd.put(53 + 19 * (int)i, 5, sites[i].first);
          bd.put(58 + 19 * (int)i, 14, sites[i].second);
        }
        dcr::Frame fr;
        CHECK(dcr::parseLine(dcr1_line(bd, 43, seq, kEpoch, 56, 0),
                             fr));
        return fr;
      };
      // Frame 1: 3 storm + 1 icing. Frame 2 (+20 s): 2 more
      // icing + 1 fog + a repeat of a buffered storm area.
      // Same kinds across frames must merge into one line.
      CHECK(gpipe.offer_satellite_frame(
                marine_multi(20, 501,
                             {{22, 300}, {22, 301}, {22, 302},
                              {10, 303}}),
                kEpoch) == OfferResult::kBuffered);
      CHECK(gpipe.queue_size() == 0);
      CHECK(gpipe.flush_marine(kEpoch + 119) == 0);
      CHECK(gpipe.queue_size() == 0);
      CHECK(gpipe.offer_satellite_frame(
                marine_multi(20, 502,
                             {{10, 304}, {10, 305}, {11, 306},
                              {22, 300}}),
                kEpoch + 20) == OfferResult::kBuffered);
      // Deadline is fixed from the first frame, not extended.
      CHECK(gpipe.flush_marine(kEpoch + 120) > 0);
      CHECK(gpipe.last_lines().size() == 4);  // title+storm+icing+fog
      CHECK(gpipe.last_lines()[0].rfind("[[MARINE WARNING]]", 0) ==
            0);
      CHECK(gpipe.last_lines()[1].rfind("[MW] <Lv.3> Storm: ", 0) ==
            0);
      CHECK(gpipe.last_lines()[2].rfind("[MW] Icing: ", 0) == 0);
      CHECK(gpipe.last_lines()[3].rfind("[MW] Dense fog: ", 0) == 0);
      {
        // Icing merged across frames: 3 areas, 2 separators.
        const std::string& gl = gpipe.last_lines()[2];
        size_t seps = 0, pos = 0;
        while ((pos = gl.find(" | ", pos)) != std::string::npos) {
          ++seps;
          pos += 3;
        }
        CHECK(seps == 2);
      }
      for (const auto& l : gpipe.last_lines()) {
        CHECK(l.size() <= 200);
        if (l.rfind("[MW] ", 0) != 0) continue;
        size_t colon = l.find(": ");
        CHECK(colon != std::string::npos);
        size_t seg = colon + 2;
        while (seg < l.size()) {
          CHECK(l[seg] >= 'A' && l[seg] <= 'Z');
          size_t pipe = l.find(" | ", seg);
          if (pipe == std::string::npos) break;
          seg = pipe + 3;
        }
      }
      while (gpipe.pop()) {}
      // Unchanged repeat after flush: suppressed.
      CHECK(gpipe.offer_satellite_frame(
                marine_multi(21, 503, {{22, 300}, {10, 303}}),
                kEpoch + 180) == OfferResult::kSuppressedArbiter);
      // Upgrade one area + first report another, same batch.
      CHECK(gpipe.offer_satellite_frame(
                marine_multi(22, 504, {{23, 300}, {22, 307}}),
                kEpoch + 240) == OfferResult::kBuffered);
      CHECK(gpipe.flush_marine(kEpoch + 360) > 0);
      bool saw_ug = false, saw_grouped_new = false;
      for (const auto& l : gpipe.last_lines()) {
        if (l.rfind("[MW] <U/G Lv.4> Typhoon: ", 0) == 0)
          saw_ug = true;
        if (l.rfind("[MW] <Lv.3> Storm: ", 0) == 0)
          saw_grouped_new = true;
      }
      CHECK(saw_ug && saw_grouped_new);
      while (gpipe.pop()) {}
      // A different announcement title flushes the held batch
      // immediately instead of merging into it.
      CHECK(gpipe.offer_satellite_frame(
                marine_multi(23, 505, {{0, 301}}), kEpoch + 420) ==
            OfferResult::kBuffered);
      CHECK(gpipe.offer_satellite_frame(
                marine_multi(24, 506, {{11, 308}}), kEpoch + 440) ==
            OfferResult::kBuffered);
      // The minute-23 lift batch went out on the title change.
      bool saw_lift = false;
      for (const auto& l : gpipe.last_lines())
        if (l.rfind("[MW] <LIFTED>: ", 0) == 0) saw_lift = true;
      CHECK(saw_lift);
      while (gpipe.pop()) {}
      CHECK(gpipe.flush_marine(kEpoch + 560) > 0);
      CHECK(gpipe.last_lines()[0].rfind("[[MARINE WARNING]]", 0) ==
            0);
      CHECK(gpipe.last_lines()[1].rfind("[MW] Dense fog: ", 0) == 0);
      while (gpipe.pop()) {}
      // Region gaining another kind inside the window: both
      // kinds stay (per-kind state, 2026-12-24 fix); the
      // earlier fog entry is not replaced by the storm.
      CHECK(gpipe.offer_satellite_frame(
                marine_multi(25, 507, {{11, 309}, {11, 310}}),
                kEpoch + 620) == OfferResult::kBuffered);
      CHECK(gpipe.offer_satellite_frame(
                marine_multi(25, 508, {{22, 309}}), kEpoch + 640) ==
            OfferResult::kBuffered);
      CHECK(gpipe.flush_marine(kEpoch + 740) > 0);
      int fog_areas = 0, storm_lines = 0;
      for (const auto& l : gpipe.last_lines()) {
        if (l.rfind("[MW] Dense fog: ", 0) == 0) {
          fog_areas = 1;
          size_t pos = 0;
          while ((pos = l.find(" | ", pos)) != std::string::npos) {
            ++fog_areas;
            pos += 3;
          }
        }
        if (l.rfind("[MW] <Lv.3> Storm: ", 0) == 0) ++storm_lines;
      }
      CHECK(fog_areas == 2 && storm_lines == 1);
      while (gpipe.pop()) {}
      // Many areas of one kind split at <=200 B with the same
      // prefix repeated on continuation lines.
      {
        std::vector<std::pair<int, int>> many;
        for (int i = 0; i < 10; ++i) many.push_back({10, 400 + i});
        CHECK(gpipe.offer_satellite_frame(
                  marine_multi(26, 509, many), kEpoch + 800) ==
              OfferResult::kBuffered);
        CHECK(gpipe.flush_marine(kEpoch + 920) > 0);
        int icing_lines = 0;
        for (const auto& l : gpipe.last_lines()) {
          CHECK(l.size() <= 200);
          if (l.rfind("[MW] Icing: ", 0) == 0) ++icing_lines;
        }
        CHECK(icing_lines >= 2);
        while (gpipe.pop()) {}
      }
      // State applied at flush persists: unchanged repeat DUP.
      CHECK(gpipe.offer_satellite_frame(
                marine_multi(27, 510, {{10, 400}}), kEpoch + 980) ==
            OfferResult::kSuppressedArbiter);
    }
    // Marine delayed suffix + aggregation restart recovery
    // (0.2.20): the announcement in these frames is 07:20 UTC
    // = 16:20 JST; kEpoch is 14:10 JST, so a first reception at
    // 16:51 JST is delayed and the title gains
    // " <DELAYED 16:51>" at its end, while
    // a prompt reception keeps the settled title shape.  The
    // aggregated batch itself is not persisted: sent-state is
    // applied only at flush, so after a restart during the
    // 120 s window the repeated broadcast re-aggregates and
    // sends once.
    {
      Pipeline dpipe(&dcr_dict);
      CHECK(dpipe.offer_satellite_frame(marine(21, 700, 20, 701),
                                        kEpoch + 9600) ==
            OfferResult::kBuffered);
      std::string pre_flush = dpipe.serialize_state();
      Pipeline rpipe(&dcr_dict);
      CHECK(rpipe.restore_state(pre_flush) >= 0);
      CHECK(rpipe.offer_satellite_frame(marine(21, 700, 20, 702),
                                        kEpoch + 9660) ==
            OfferResult::kBuffered);
      CHECK(rpipe.flush_marine(kEpoch + 9780) > 0);
      CHECK(rpipe.last_lines().size() == 2);  // title + 1 kind
      const std::string& dt = rpipe.last_lines()[0];
      CHECK(dt.size() > 16 &&
            dt.compare(dt.size() - 16, 16, " <DELAYED 16:51>") ==
                0);
      while (rpipe.pop()) {}
      // Prompt reception (16:30 JST): no suffix.
      Pipeline ppipe(&dcr_dict);
      CHECK(ppipe.offer_satellite_frame(
                marine(21, 701, 20, 703), kEpoch + 8400) ==
            OfferResult::kBuffered);
      CHECK(ppipe.flush_marine(kEpoch + 8520) > 0);
      CHECK(ppipe.last_lines()[0].find("DELAYED") ==
            std::string::npos);
      while (ppipe.pop()) {}
    }
    // Marine per-kind state (2026-12-24 fix): one region can
    // carry wind + icing + dense fog at once.  The sent-state
    // key is (region, kind category), so repeats of the whole
    // set are DUP instead of each kind looking like a change
    // of the previous one every aggregation window.
    {
      Pipeline kpipe(&dcr_dict);
      auto marine_multi = [&](int minute, uint32_t seq,
                              std::vector<std::pair<int, int>> sites) {
        Builder bd = mt43(1, 14, 12, 8, 7, minute, 0);
        for (size_t i = 0; i < sites.size(); ++i) {
          bd.put(53 + 19 * (int)i, 5, sites[i].first);
          bd.put(58 + 19 * (int)i, 14, sites[i].second);
        }
        dcr::Frame fr;
        CHECK(dcr::parseLine(dcr1_line(bd, 43, seq, kEpoch, 56, 0),
                             fr));
        return fr;
      };
      // Same region 600: Gale + Icing + Dense fog in one frame.
      CHECK(kpipe.offer_satellite_frame(
                marine_multi(30, 601,
                             {{21, 600}, {10, 600}, {11, 600}}),
                kEpoch) == OfferResult::kBuffered);
      CHECK(kpipe.flush_marine(kEpoch + 120) > 0);
      CHECK(kpipe.last_lines().size() == 4);  // title + 3 kinds
      int titles = 0;
      for (const auto& l : kpipe.last_lines()) {
        CHECK(l.size() <= 200);
        if (l.rfind("[[MARINE WARNING]]", 0) == 0) ++titles;
      }
      CHECK(titles == 1);
      while (kpipe.pop()) {}
      // #MW DM reply lists all three kinds for the region.
      CHECK(kpipe.marine_dm_entries().size() == 3);
      // Repeats of the same set (whole, and split across
      // frames in a different order) send nothing again.
      CHECK(kpipe.offer_satellite_frame(
                marine_multi(31, 602,
                             {{21, 600}, {10, 600}, {11, 600}}),
                kEpoch + 300) ==
            OfferResult::kSuppressedArbiter);
      CHECK(kpipe.offer_satellite_frame(
                marine_multi(32, 603, {{10, 600}}), kEpoch + 360) ==
            OfferResult::kSuppressedArbiter);
      CHECK(kpipe.offer_satellite_frame(
                marine_multi(33, 604, {{11, 600}, {21, 600}}),
                kEpoch + 420) ==
            OfferResult::kSuppressedArbiter);
      CHECK(kpipe.queue_size() == 0);
      // Fetch-path marine text (own snapshot identity in the
      // sketch) must not erase the satellite per-kind state.
      kpipe.offer_network_text("[MW] Dense fog: (code 1234)", 5,
                               kEpoch + 430);
      kpipe.offer_network_text("[MW] <LIFTED>: Dense fog: "
                               "(code 1234)",
                               5, kEpoch + 440);
      while (kpipe.pop()) {}
      CHECK(kpipe.marine_dm_entries().size() == 3);
      CHECK(kpipe.offer_satellite_frame(
                marine_multi(34, 605,
                             {{21, 600}, {10, 600}, {11, 600}}),
                kEpoch + 480) ==
            OfferResult::kSuppressedArbiter);
      // Wind level change resends only the wind category; the
      // unchanged fog in the same frame stays suppressed.
      CHECK(kpipe.offer_satellite_frame(
                marine_multi(35, 606, {{22, 600}, {11, 600}}),
                kEpoch + 540) == OfferResult::kBuffered);
      CHECK(kpipe.flush_marine(kEpoch + 660) > 0);
      CHECK(kpipe.last_lines().size() == 2);  // title + wind only
      CHECK(kpipe.last_lines()[1].rfind(
                "[MW] <U/G Lv.3> Storm: ", 0) == 0);
      while (kpipe.pop()) {}
      CHECK(kpipe.marine_dm_entries().size() == 3);
      // Lift clears every category of the region, one line;
      // a duplicate lift site in the same frame stays one.
      CHECK(kpipe.offer_satellite_frame(
                marine_multi(36, 607, {{0, 600}, {0, 600}}),
                kEpoch + 720) == OfferResult::kBuffered);
      CHECK(kpipe.flush_marine(kEpoch + 840) > 0);
      int lift_lines = 0;
      for (const auto& l : kpipe.last_lines())
        if (l.rfind("[MW] <LIFTED>: ", 0) == 0) ++lift_lines;
      CHECK(lift_lines == 1);
      CHECK(kpipe.last_lines().size() == 2);  // title + lift
      while (kpipe.pop()) {}
      CHECK(kpipe.marine_dm_entries().empty());
      CHECK(kpipe.offer_satellite_frame(
                marine_multi(37, 608, {{0, 600}}), kEpoch + 900) ==
            OfferResult::kSuppressedArbiter);
      // Absence from a frame is not a lift: region 601 fog
      // stays known while other regions report.
      CHECK(kpipe.offer_satellite_frame(
                marine_multi(38, 609, {{11, 601}}), kEpoch + 960) ==
            OfferResult::kBuffered);
      CHECK(kpipe.flush_marine(kEpoch + 1080) > 0);
      while (kpipe.pop()) {}
      CHECK(kpipe.offer_satellite_frame(
                marine_multi(39, 610, {{10, 602}}), kEpoch + 1140) ==
            OfferResult::kBuffered);
      CHECK(kpipe.flush_marine(kEpoch + 1260) > 0);
      while (kpipe.pop()) {}
      CHECK(kpipe.marine_dm_entries().size() == 2);
    }
    // Title suppression persists across reboot (2026-12-24
    // fix), old state form migrates, corrupt state is skipped.
    {
      Pipeline before(&dcr_dict);
      auto marine_multi = [&](int minute, uint32_t seq,
                              std::vector<std::pair<int, int>> sites) {
        Builder bd = mt43(1, 14, 12, 8, 7, minute, 0);
        for (size_t i = 0; i < sites.size(); ++i) {
          bd.put(53 + 19 * (int)i, 5, sites[i].first);
          bd.put(58 + 19 * (int)i, 14, sites[i].second);
        }
        dcr::Frame fr;
        CHECK(dcr::parseLine(dcr1_line(bd, 43, seq, kEpoch, 56, 0),
                             fr));
        return fr;
      };
      CHECK(before.offer_satellite_frame(
                marine_multi(40, 701, {{10, 700}}), kEpoch) ==
            OfferResult::kBuffered);
      CHECK(before.flush_marine(kEpoch + 120) > 0);
      CHECK(before.last_lines()[0].rfind("[[MARINE WARNING]]",
                                          0) == 0);
      while (before.pop()) {}
      std::string state = before.serialize_state();
      // Reboot inside the next aggregation of the same
      // announcement: restore, buffer a new kind under the
      // same title, flush -- the title must not repeat.
      Pipeline after(&dcr_dict);
      CHECK(after.restore_state(state) > 0);
      CHECK(after.offer_satellite_frame(
                marine_multi(40, 702, {{11, 701}}), kEpoch + 180) ==
            OfferResult::kBuffered);
      CHECK(after.flush_marine(kEpoch + 300) > 0);
      CHECK(after.last_lines().size() == 1);
      CHECK(after.last_lines()[0].rfind("[MW] Dense fog: ", 0) ==
            0);
      while (after.pop()) {}
      // Old form (one code per region, up to 0.2.16) migrates:
      // the recorded kind stays DUP; a kind the old form never
      // recorded sends once, then settles.
      Pipeline migrated(&dcr_dict);
      CHECK(migrated.restore_state(
                "JPEQLITE-STATE 1\nM\t800\t21\n") == 1);
      CHECK(migrated.offer_satellite_frame(
                marine_multi(41, 703, {{21, 800}}), kEpoch) ==
            OfferResult::kSuppressedArbiter);
      CHECK(migrated.offer_satellite_frame(
                marine_multi(42, 704, {{11, 800}}), kEpoch + 60) ==
            OfferResult::kBuffered);
      CHECK(migrated.flush_marine(kEpoch + 180) > 0);
      while (migrated.pop()) {}
      CHECK(migrated.offer_satellite_frame(
                marine_multi(43, 705,
                             {{21, 800}, {11, 800}}),
                kEpoch + 240) ==
            OfferResult::kSuppressedArbiter);
      // Corrupt state lines are skipped; boot proceeds with
      // no state instead of failing.
      Pipeline corrupt(&dcr_dict);
      CHECK(corrupt.restore_state(
                "JPEQLITE-STATE 1\n"
                "M\t99999\t99\t99\n"
                "M\tx\ty\n"
                "M\t800\t11\t21\n"
                "T\t-5\tfoo\n"
                "T\t123\t\n"
                "garbage line\n") == 0);
      CHECK(corrupt.marine_dm_entries().empty());
      CHECK(corrupt.offer_satellite_frame(
                marine_multi(44, 706, {{21, 800}}), kEpoch) ==
            OfferResult::kBuffered);
      CHECK(corrupt.flush_marine(kEpoch + 120) > 0);
      while (corrupt.pop()) {}
    }
    // Different announcement time: the held batch is sent
    // first, then the new batch aggregates on its own window.
    // 200-byte split keeps one title.
    {
      Pipeline dpipe(&dcr_dict);
      auto marine_multi = [&](int minute, uint32_t seq,
                              std::vector<std::pair<int, int>> sites) {
        Builder bd = mt43(1, 14, 12, 8, 7, minute, 0);
        for (size_t i = 0; i < sites.size(); ++i) {
          bd.put(53 + 19 * (int)i, 5, sites[i].first);
          bd.put(58 + 19 * (int)i, 14, sites[i].second);
        }
        dcr::Frame fr;
        CHECK(dcr::parseLine(dcr1_line(bd, 43, seq, kEpoch, 56, 0),
                             fr));
        return fr;
      };
      CHECK(dpipe.offer_satellite_frame(
                marine_multi(50, 801, {{10, 900}}), kEpoch) ==
            OfferResult::kBuffered);
      CHECK(dpipe.queue_size() == 0);
      CHECK(dpipe.offer_satellite_frame(
                marine_multi(51, 802, {{11, 901}}), kEpoch + 20) ==
            OfferResult::kBuffered);
      // Held minute-50 batch went out on the title change.
      CHECK(dpipe.queue_size() > 0);
      CHECK(dpipe.last_lines().size() == 2);
      CHECK(dpipe.last_lines()[1].rfind("[MW] Icing: ", 0) == 0);
      while (dpipe.pop()) {}
      CHECK(dpipe.flush_marine(kEpoch + 139) == 0);
      CHECK(dpipe.flush_marine(kEpoch + 140) > 0);
      CHECK(dpipe.last_lines().size() == 2);
      CHECK(dpipe.last_lines()[0].rfind("[[MARINE WARNING]]",
                                         0) == 0);
      CHECK(dpipe.last_lines()[1].rfind("[MW] Dense fog: ", 0) ==
            0);
      while (dpipe.pop()) {}
      // Many areas, one kind: lines and queued chunks stay
      // within 200 bytes and the title appears once.
      std::vector<std::pair<int, int>> many;
      for (int i = 0; i < 8; ++i) many.push_back({10, 1000 + i});
      CHECK(dpipe.offer_satellite_frame(
                marine_multi(52, 803, many), kEpoch + 200) ==
            OfferResult::kBuffered);
      CHECK(dpipe.flush_marine(kEpoch + 320) > 0);
      int titles = 0, icing_lines = 0;
      for (const auto& l : dpipe.last_lines()) {
        CHECK(l.size() <= 200);
        if (l.rfind("[[MARINE WARNING]]", 0) == 0) ++titles;
        if (l.rfind("[MW] Icing: ", 0) == 0) ++icing_lines;
      }
      if (titles != 1)
        for (const auto& l : dpipe.last_lines())
          std::printf("marine-split line: %s\n", l.c_str());
      CHECK(titles == 1);
      CHECK(icing_lines >= 2);
      while (auto item = dpipe.pop()) CHECK(item->text.size() <= 200);
    }
    // marine_min_level with per-kind state: a downgrade below
    // the threshold still notifies once (wind category), the
    // fog entry neither erases the wind level nor blocks the
    // lift of a fog-only region.
    {
      Pipeline lpipe(&dcr_dict);
      auto cfg = jpeq_lite::runtime_config::defaults();
      cfg.marine_min_level = 2;
      lpipe.set_runtime_config(cfg);
      auto marine_multi = [&](int minute, uint32_t seq,
                              std::vector<std::pair<int, int>> sites) {
        Builder bd = mt43(1, 14, 12, 8, 7, minute, 0);
        for (size_t i = 0; i < sites.size(); ++i) {
          bd.put(53 + 19 * (int)i, 5, sites[i].first);
          bd.put(58 + 19 * (int)i, 14, sites[i].second);
        }
        dcr::Frame fr;
        CHECK(dcr::parseLine(dcr1_line(bd, 43, seq, kEpoch, 56, 0),
                             fr));
        return fr;
      };
      CHECK(lpipe.offer_satellite_frame(
                marine_multi(53, 901, {{21, 1100}, {11, 1100}}),
                kEpoch) == OfferResult::kBuffered);
      CHECK(lpipe.flush_marine(kEpoch + 120) > 0);
      while (lpipe.pop()) {}
      // Downgrade Lv.2 -> Lv.1: notified once as D/G.
      CHECK(lpipe.offer_satellite_frame(
                marine_multi(54, 902, {{20, 1100}}), kEpoch + 180) ==
            OfferResult::kBuffered);
      CHECK(lpipe.flush_marine(kEpoch + 300) > 0);
      CHECK(lpipe.last_lines().size() == 2);
      CHECK(lpipe.last_lines()[1].rfind(
                "[MW] <D/G Lv.1> Wind: ", 0) == 0);
      while (lpipe.pop()) {}
      // Fog repeat still DUP after the wind change.
      CHECK(lpipe.offer_satellite_frame(
                marine_multi(55, 903, {{11, 1100}}), kEpoch + 360) ==
            OfferResult::kSuppressedArbiter);
      // Lift of a fog-only region passes the level gate
      // because a warning of some kind is known.
      CHECK(lpipe.offer_satellite_frame(
                marine_multi(56, 904, {{11, 1101}}), kEpoch + 420) ==
            OfferResult::kBuffered);
      CHECK(lpipe.flush_marine(kEpoch + 540) > 0);
      while (lpipe.pop()) {}
      CHECK(lpipe.offer_satellite_frame(
                marine_multi(57, 905, {{0, 1101}}), kEpoch + 600) ==
            OfferResult::kBuffered);
      CHECK(lpipe.flush_marine(kEpoch + 720) > 0);
      CHECK(lpipe.last_lines().size() == 2);
      CHECK(lpipe.last_lines()[1].rfind("[MW] <LIFTED>: ", 0) ==
            0);
      while (lpipe.pop()) {}
    }
    // Aggregation buffer cap (2026-12-24 panic audit): an
    // announcement stream adding distinct areas without end
    // flushes early at the cap instead of growing the buffer
    // without limit; the continuation keeps the same title
    // suppressed and every area is recorded once.
    {
      Pipeline cpipe(&dcr_dict);
      auto marine_multi = [&](int minute, uint32_t seq,
                              std::vector<std::pair<int, int>> sites) {
        Builder bd = mt43(1, 14, 12, 8, 7, minute, 0);
        for (size_t i = 0; i < sites.size(); ++i) {
          bd.put(53 + 19 * (int)i, 5, sites[i].first);
          bd.put(58 + 19 * (int)i, 14, sites[i].second);
        }
        dcr::Frame fr;
        CHECK(dcr::parseLine(dcr1_line(bd, 43, seq, kEpoch, 56, 0),
                             fr));
        return fr;
      };
      int early_flushes = 0;
      for (int f = 0; f < 40; ++f) {
        std::vector<std::pair<int, int>> sites;
        for (int i = 0; i < 8; ++i)
          sites.push_back({10, 2000 + f * 8 + i});
        CHECK(cpipe.offer_satellite_frame(
                  marine_multi(58, 1001 + f, sites), kEpoch + f) ==
              OfferResult::kBuffered);
        if (cpipe.queue_size() > 0) ++early_flushes;
        while (cpipe.pop()) {}
      }
      CHECK(early_flushes >= 1);  // cap flushed before 120 s
      CHECK(cpipe.flush_marine(kEpoch + 200, true) > 0);
      int titles = 0;
      for (const auto& l : cpipe.last_lines()) {
        CHECK(l.size() <= 200);
        if (l.rfind("[[MARINE WARNING]]", 0) == 0) ++titles;
      }
      CHECK(titles == 0);  // same announcement: title once total
      while (cpipe.pop()) {}
      CHECK(cpipe.marine_dm_entries().size() == 320);
    }
    // Priority ranks (2026-12-17, YNGMT): EEW (2, interrupt)
    // first, then tsunami (3), EQ (4), marine (5).
    {
      Pipeline qpipe(&dcr_dict, &jpeq_dict);
      qpipe.offer_network_text("[MW] <Lv.2> Gale|Off Hidaka", 5,
                               kEpoch);
      qpipe.offer_network_text("[[EARTHQUAKE]] EQ line", 4,
                               kEpoch);
      qpipe.offer_network_text("[[TSUNAMI WR]] TSU line", 3,
                               kEpoch);
      jpeq_lite::EewEvent ev;
      ev.code = 562;
      ev.eventId = "evt-q";
      ev.serial = 1;
      ev.hypocenterName = "千葉県北東部";
      ev.magnitude = 6.1;
      ev.depthKm = 40;
      ev.latitude = 35.6;
      ev.longitude = 140.1;
      ev.originTimeDisplay = "2026/12/08 14:10";
      ev.maxScale = 50;
      jpeq_lite::RenderOptions ropt;
      CHECK(qpipe.offer_network_eew(ev, ropt, kEpoch) ==
            OfferResult::kQueued);
      auto first = qpipe.pop();
      CHECK(first && first->interrupt &&
            first->text.rfind("[EEW #1]", 0) == 0);
      auto second = qpipe.pop();
      CHECK(second && second->text.rfind("[[TSUNAMI WR]]", 0) == 0);
      auto third = qpipe.pop();
      CHECK(third &&
            third->text.rfind("[[EARTHQUAKE]]", 0) == 0);
      auto fourth = qpipe.pop();
      CHECK(fourth &&
            fourth->text.rfind("[MW]", 0) == 0);
      // Same ID+serial duplicate suppressed; new serial (update)
      // sends even with unchanged magnitude/intensity; cancel
      // sends once, repeat cancel suppressed (Python handle_eew).
      CHECK(qpipe.offer_network_eew(ev, ropt, kEpoch + 10) ==
            OfferResult::kSuppressedArbiter);
      ev.serial = 2;
      CHECK(qpipe.offer_network_eew(ev, ropt, kEpoch + 20) ==
            OfferResult::kQueued);
      while (qpipe.pop()) {}
      ev.isCancel = true;
      CHECK(qpipe.offer_network_eew(ev, ropt, kEpoch + 30,
                                    "summary") ==
            OfferResult::kQueued);
      while (qpipe.pop()) {}
      CHECK(qpipe.offer_network_eew(ev, ropt, kEpoch + 40,
                                    "summary") ==
            OfferResult::kSuppressedArbiter);
    }
    // Settings logic: defaults, stepping, toggles, layout.
    auto sc = jpeq_lite::runtime_config::defaults();
    CHECK(sc.min_sendo_scale == 10 && sc.eew_min_scale == 30);
    CHECK(sc.weather_min_level == 3 && sc.marine_min_level == 1);
    CHECK(jpeq_settings::value_text(
              sc, jpeq_settings::Item::kMarineLevel) == "ALL");
    CHECK(jpeq_settings::adjust(
        sc, jpeq_settings::Item::kEqThreshold, 1));
    CHECK(sc.min_sendo_scale == 20);
    CHECK(jpeq_settings::adjust(
        sc, jpeq_settings::Item::kLora, 1));
    CHECK(!sc.use_lora);
    CHECK(jpeq_settings::adjust(
        sc, jpeq_settings::Item::kScheduledHours, 1));
    CHECK(sc.scheduled_test_hour_count == 2);
    // Brightness dimming + screen timeout (2026-12-17).
    CHECK(jpeq_display::dim_rgb565(0xFFFF, 100) == 0xFFFF);
    CHECK(jpeq_display::dim_rgb565(0xFFFF, 50) == 0x7BEF);
    CHECK(jpeq_display::dim_rgb565(0xFFFF, 0) ==
          jpeq_display::dim_rgb565(0xFFFF, 10));
    CHECK(jpeq_display::dim_rgb565(0x0000, 50) == 0x0000);
    CHECK(!jpeq_display::display_timed_out(0, true, false, 999999, 0));
    CHECK(!jpeq_display::display_timed_out(60, true, true, 999999, 0));
    CHECK(!jpeq_display::display_timed_out(60, false, false, 999999, 0));
    CHECK(!jpeq_display::display_timed_out(60, true, false, 60000, 0));
    CHECK(jpeq_display::display_timed_out(60, true, false, 60001, 0));
    auto rows = jpeq_settings::layout_rows(
        {100, 100, 100, 100, 100}, 320, 6);
    CHECK(rows.size() == 2 && rows[1] == 3);
    // Display stack budget (2026-12-17 canary crash loop): the
    // settings build's display_task frame measured 4336 bytes;
    // a 6144-byte stack left <2 KiB for Serial.printf/draw
    // callees.  The PSRAM stack must keep >=8 KiB below the
    // measured frame, and a RuntimeConfig copy (settings working
    // copy / cfg_snapshot temporary) must stay accounted for.
    CHECK(jpeq_settings::kDisplayTaskStackBytes >= 16384);
    CHECK(jpeq_settings::kDisplayTaskStackBytes -
              jpeq_settings::kDisplayTaskFrameBytesMeasured >=
          8192);
    CHECK(sizeof(jpeq_lite::runtime_config::RuntimeConfig) <= 512);
  }

  // ---- MT44 J-ALERT outranks queued normal text (priority 0)
  CHECK(pipe.offer_network_text("[WX] normal weather text",
                                jpeq_lite::priority::kNormalWeather,
                                kEpoch + 200) == 1);
  Builder ja;
  ja.put(0, 8, 0x9A).put(8, 6, 44)
    .put(24, 2, 1).put(26, 9, 111).put(35, 5, 2)   // A1 alert, JP, J-ALERT
    .put(40, 7, 1).put(47, 2, 3)                   // hazard, severity
    .put(70, 10, 1).put(214, 6, 1);                // instruction, Vn
  CHECK(dcr::parseLine(dcr1_line(ja, 44, 4, kEpoch + 200, 57, 0), f));
  CHECK(pipe.offer_satellite_frame(f, kEpoch + 200) == OfferResult::kQueued);
  item = pipe.pop();
  CHECK(item.has_value() && item->priority == jpeq_lite::priority::kJalert);
  if (item) std::printf("  j-alert: %s\n", item->text.c_str());
  while (pipe.pop()) {}

  // ---- MT44 L-ALERT provider 1 (FMMC) is priority 1, not 7
  // (2026-12-20: provider 1 was missing from satellite_priority,
  // so L-ALERT queued at kNormalOther with no interrupt).
  // A1=1 alert form must also carry no [[TEST]] prefix.
  {
    Builder la;
    la.put(0, 8, 0x9A).put(8, 6, 44)
      .put(24, 2, 1).put(26, 9, 111).put(35, 5, 1)  // alert, JP, FMMC
      .put(40, 7, 74).put(47, 2, 2)                 // rainfall, moderate
      .put(214, 6, 1);                              // Vn
    CHECK(dcr::parseLine(dcr1_line(la, 44, 5, kEpoch + 300, 57, 0), f));
    CHECK(pipe.offer_satellite_frame(f, kEpoch + 300) ==
          OfferResult::kQueued);
    item = pipe.pop();
    CHECK(item.has_value() &&
          item->priority == jpeq_lite::priority::kJalert);
    CHECK(item.has_value() &&
          item->text.find("<<L-ALERT>>") != std::string::npos);
    CHECK(item.has_value() &&
          item->text.find("[[TEST]]") == std::string::npos);
    if (item) std::printf("  l-alert: %s\n", item->text.c_str());
    while (pipe.pop()) {}
  }
  // Provider 4 L-ALERT form keeps priority 1 as before.
  {
    Builder la4;
    la4.put(0, 8, 0x9A).put(8, 6, 44)
      .put(24, 2, 1).put(26, 9, 111).put(35, 5, 4)
      .put(40, 7, 74).put(47, 2, 2).put(214, 6, 1);
    CHECK(dcr::parseLine(dcr1_line(la4, 44, 6, kEpoch + 400, 57, 0), f));
    CHECK(pipe.offer_satellite_frame(f, kEpoch + 400) ==
          OfferResult::kQueued);
    item = pipe.pop();
    CHECK(item.has_value() &&
          item->priority == jpeq_lite::priority::kJalert);
    while (pipe.pop()) {}
  }
  // Genuine L-ALERT test telegram (A1=0, provider 1, hazard
  // set, Ehime 2026-12-18 form) still sends, marked [[TEST]].
  {
    Builder lt;
    lt.put(0, 8, 0x9A).put(8, 6, 44)
      .put(24, 2, 0).put(26, 9, 111).put(35, 5, 1)  // test, JP, FMMC
      .put(40, 7, 74).put(47, 2, 1)
      .put(146, 16, 38201).put(214, 6, 1);  // EX1 municipality
    CHECK(dcr::parseLine(dcr1_line(lt, 44, 7, kEpoch + 500, 57, 0), f));
    CHECK(pipe.offer_satellite_frame(f, kEpoch + 500) ==
          OfferResult::kQueued);
    item = pipe.pop();
    CHECK(item.has_value() &&
          item->text.find("[[TEST]] <<L-ALERT>>") != std::string::npos);
    while (pipe.pop()) {}
  }
  // ---- Null DCX is not a TEST telegram (2026-12-19 16:21
  // raw C6B2E40DE0...: A1=0, A2=111, A3=0, A4=0, Vn=0, all
  // other fields zero).  It went out as 9 lines of
  // [[TEST]] [[LOCAL GOVERNMENT INFO]]; now suppressed.
  {
    Builder null_dcx;
    null_dcx.put(0, 8, 0x9A).put(8, 6, 44)
      .put(24, 2, 0).put(26, 9, 111).put(35, 5, 0)
      .put(40, 7, 0).put(214, 6, 0);
    dcr::Mt44 nm;
    CHECK(dcr::decodeMt44(null_dcx.b, nm) && nm.empty && nm.test);
    CHECK(dcr::parseLine(
        dcr1_line(null_dcx, 44, 8, kEpoch + 600, 57, 0), f));
    CHECK(pipe.offer_satellite_frame(f, kEpoch + 600) ==
          OfferResult::kEmpty);
    CHECK(!pipe.pop().has_value());
  }

  // ---- MT44 content change emits; unchanged repeat does not
  // (2026-12-22 audit: severity/instruction/target/onset
  // changes were discarded as duplicates by the narrow key).
  {
    Pipeline cpipe(&dcr_dict);
    auto mt44_frame = [&](int severity, int instruction,
                          uint64_t ex9, int seq) {
      Builder b;
      b.put(0, 8, 0x9A).put(8, 6, 44)
        .put(24, 2, 1).put(26, 9, 111).put(35, 5, 1)
        .put(40, 7, 74).put(47, 2, severity)
        .put(70, 10, instruction)
        .put(146, 1, 0).put(147, 64, ex9)
        .put(214, 6, 1);
      dcr::Frame fr;
      CHECK(dcr::parseLine(
          dcr1_line(b, 44, seq, kEpoch + 700, 57, 0), fr));
      return fr;
    };
    uint64_t ex9a = uint64_t(43) << 56;
    uint64_t ex9b = uint64_t(44) << 56;
    CHECK(cpipe.offer_satellite_frame(
              mt44_frame(2, 100, ex9a, 20), kEpoch + 700) ==
          OfferResult::kQueued);
    while (cpipe.pop()) {}
    // Identical repeat: exact duplicate.
    CHECK(cpipe.offer_satellite_frame(
              mt44_frame(2, 100, ex9a, 21), kEpoch + 704) ==
          OfferResult::kSuppressedExactDup);
    // Severity change emits.
    CHECK(cpipe.offer_satellite_frame(
              mt44_frame(3, 100, ex9a, 22), kEpoch + 708) ==
          OfferResult::kQueued);
    while (cpipe.pop()) {}
    // Instruction change emits.
    CHECK(cpipe.offer_satellite_frame(
              mt44_frame(3, 101, ex9a, 23), kEpoch + 712) ==
          OfferResult::kQueued);
    while (cpipe.pop()) {}
    // Target-area change emits.
    CHECK(cpipe.offer_satellite_frame(
              mt44_frame(3, 101, ex9b, 24), kEpoch + 716) ==
          OfferResult::kQueued);
    while (cpipe.pop()) {}
    // Back to the earlier content emits again (not a dup).
    CHECK(cpipe.offer_satellite_frame(
              mt44_frame(2, 100, ex9a, 25), kEpoch + 720) ==
          OfferResult::kQueued);
    while (cpipe.pop()) {}
  }
  // ---- Foreign MT44: normal priority, not ENABLE_JALERT-gated
  // (2026-12-22 audit: provider alone decided both).
  {
    Pipeline fpipe(&dcr_dict);
    auto cfg = jpeq_lite::runtime_config::defaults();
    cfg.enable_jalert = false;
    fpipe.set_runtime_config(cfg);
    Builder fb;
    fb.put(0, 8, 0x9A).put(8, 6, 44)
      .put(24, 2, 1).put(26, 9, 840).put(35, 5, 2)
      .put(40, 7, 40).put(47, 2, 3).put(70, 10, 100)
      .put(214, 6, 1);
    dcr::Frame fr;
    CHECK(dcr::parseLine(dcr1_line(fb, 44, 30, kEpoch + 800, 57, 0),
                         fr));
    CHECK(fpipe.offer_satellite_frame(fr, kEpoch + 800) ==
          OfferResult::kQueued);
    item = fpipe.pop();
    CHECK(item.has_value() &&
          item->priority == jpeq_lite::priority::kNormalOther);
    while (fpipe.pop()) {}
    // Japan provider 2 with ENABLE_JALERT off is disabled.
    Builder jb;
    jb.put(0, 8, 0x9A).put(8, 6, 44)
      .put(24, 2, 1).put(26, 9, 111).put(35, 5, 2)
      .put(40, 7, 40).put(47, 2, 3).put(70, 10, 100)
      .put(214, 6, 1);
    CHECK(dcr::parseLine(dcr1_line(jb, 44, 31, kEpoch + 804, 57, 0),
                         fr));
    CHECK(fpipe.offer_satellite_frame(fr, kEpoch + 804) ==
          OfferResult::kDisabled);
  }
  // ---- Queue-drop rollback (2026-12-22 audit): a report that
  // never entered the send queue must not stay marked sent.
  {
    Pipeline qpipe(&dcr_dict);
    for (int i = 0; i < 2200; ++i) {
      char text[64];
      std::snprintf(text, sizeof(text), "[WX] filler %d", i);
      qpipe.offer_network_text(text,
                               jpeq_lite::priority::kNormalWeather,
                               kEpoch + 900);
    }
    CHECK(qpipe.queue_size() == 2200);
    Builder fb;
    fb.put(0, 8, 0x9A).put(8, 6, 44)
      .put(24, 2, 1).put(26, 9, 840).put(35, 5, 2)
      .put(40, 7, 40).put(47, 2, 3).put(70, 10, 100)
      .put(214, 6, 1);
    dcr::Frame fr;
    CHECK(dcr::parseLine(dcr1_line(fb, 44, 40, kEpoch + 900, 57, 0),
                         fr));
    CHECK(qpipe.offer_satellite_frame(fr, kEpoch + 900) ==
          OfferResult::kNothingQueued);
    while (qpipe.pop()) {}
    // The same frame now queues: state was rolled back.
    CHECK(qpipe.offer_satellite_frame(fr, kEpoch + 904) ==
          OfferResult::kQueued);
    while (qpipe.pop()) {}
  }

  // ---- net: EEW parse + gate (duplicate dropped, cancel always sent)
  const char* eew_json =
      "{\"code\":556,\"_id\":\"ev1\",\"issue\":{\"eventId\":\"ev1\","
      "\"serial\":1},\"cancelled\":false,"
      "\"areas\":[{\"name\":\"a\",\"pref\":\"p\",\"scaleFrom\":50,"
      "\"scaleTo\":55}],\"earthquake\":{\"hypocenter\":{\"name\":\"h\","
      "\"magnitude\":6.5,\"latitude\":35.0,\"longitude\":140.0,"
      "\"depth\":40},\"origin_time\":\"2026/12/08 14:09\"}}";
  auto ev = jpeq_lite::parseP2pQuakeEew(eew_json);
  CHECK(ev.has_value() && ev->maxScale == 55 && ev->serial == 1);
  jpeq_lite::EewGate gate;
  if (ev) {
    CHECK(gate.evaluate(*ev, 1000.0) ==
          jpeq_lite::EewGate::Decision::kSend);
    CHECK(gate.evaluate(*ev, 1001.0) ==
          jpeq_lite::EewGate::Decision::kDropDuplicate);
  }

  // ---- net: simultaneous P2PQuake+Wolfx hold, first arrival
  // wins (2026-12-17).  Both routes carry the same JMA event id
  // + serial, so the shared gate drops the second copy in
  // either arrival order, and a cancel is broadcast once.
  const char* wolfx_eew_json =
      "{\"type\":\"jma_eew\",\"isWarn\":true,\"isCancel\":false,"
      "\"EventID\":\"ev1\",\"Serial\":1,\"Hypocenter\":\"h\","
      "\"Magnitude\":6.5,\"Depth\":40,\"Latitude\":35.0,"
      "\"Longitude\":140.0,\"OriginTime\":\"2026/12/08 14:09:00\","
      "\"MaxIntensity\":\"5+\"}";
  auto wev = jpeq_lite::parseWolfxEew(wolfx_eew_json);
  CHECK(wev.has_value() && wev->eventId == "ev1" &&
        wev->serial == 1 && wev->maxScale == 50);
  if (ev && wev) {
    // P2PQuake first, Wolfx copy dropped.
    jpeq_lite::EewGate g1;
    CHECK(g1.evaluate(*ev, 2000.0) ==
          jpeq_lite::EewGate::Decision::kSend);
    CHECK(g1.evaluate(*wev, 2000.5) ==
          jpeq_lite::EewGate::Decision::kDropDuplicate);
    // Wolfx first, P2PQuake copy dropped.
    jpeq_lite::EewGate g2;
    CHECK(g2.evaluate(*wev, 2000.0) ==
          jpeq_lite::EewGate::Decision::kSend);
    CHECK(g2.evaluate(*ev, 2000.5) ==
          jpeq_lite::EewGate::Decision::kDropDuplicate);
    // Next serial from either route still sends (not a dup).
    auto wev2 = *wev;
    wev2.serial = 2;
    CHECK(g1.evaluate(wev2, 2005.0) ==
          jpeq_lite::EewGate::Decision::kSend);
    // Cancel via the other route sends once; second cancel
    // (either route) is dropped.
    auto wcancel = *wev;
    wcancel.isCancel = true;
    auto pcancel = *ev;
    pcancel.isCancel = true;
    CHECK(g1.evaluate(wcancel, 2010.0) ==
          jpeq_lite::EewGate::Decision::kSendCancel);
    CHECK(g1.evaluate(pcancel, 2010.5) ==
          jpeq_lite::EewGate::Decision::kDropDuplicate);
  }

  // ---- net: weather state diff
  jpeq_lite::WeatherStateTable weather;
  jpeq_lite::AreaObservation obs;
  obs.areaCode = 123456;
  obs.kindCodes = {3};  // heavy-rain warning, level 3
  obs.reportEpoch = kEpoch;
  CHECK(weather.apply({obs}, kEpoch));
  auto changes = weather.collectSendable(kEpoch);
  CHECK(changes.size() == 1 && changes[0].maxLevel == 3);
  CHECK(weather.collectSendable(kEpoch).empty());  // no re-send unchanged

  // Rank order (2026-12-17): J/L 1, EEW 2, tsunami 3, EQ 4,
  // weather/marine 5, typhoon/flood/volcano 6, other/DM 7,
  // scheduled/memorial 8.
  CHECK(jpeq_lite::priority::kJalert == 1);
  CHECK(jpeq_lite::priority::kEew == 2);
  CHECK(jpeq_lite::priority::kTsunami == 3);
  CHECK(jpeq_lite::priority::kNormalEq == 4);
  CHECK(jpeq_lite::priority::kWeatherHeader == 5);
  CHECK(jpeq_lite::priority::weatherBody(5) == 5);
  CHECK(jpeq_lite::priority::kVolcano == 6);
  CHECK(jpeq_lite::priority::kDm == 7);
  CHECK(jpeq_lite::priority::kMemorial == 8);

  // ---- weather cross-path dedup + level round trip (2026-12-17)
  // Satellite Dc10 Ww/Pl/Ar -> Spec fields (heavy snow special,
  // Kumamoto office, issued), and the lifted form.
  {
    dcr::Mt43 m;
    m.rc = 2; m.dc = 10; m.it = 0;
    m.atMo = 12; m.atD = 16; m.atH = 21; m.atMi = 35;  // UTC
    m.ar = 1;
    m.sites.push_back({4, 0, 0, 0, 430000});  // Ww4 heavy snow
    auto specs = jpeq_lite_integration::specs_from_mt43(m, kEpoch);
    CHECK(specs.size() == 1 && specs[0].subcategory == 4 &&
          specs[0].state == 1 && specs[0].level == 5 &&
          specs[0].region == 430000);
    m.ar = 2;
    specs = jpeq_lite_integration::specs_from_mt43(m, kEpoch);
    CHECK(specs.size() == 1 && specs[0].state == 2);
  }
  {
    // Round trip: net Lv.3 -> sat Lv.5 (U/G, emits) -> net Lv.5
    // copy (suppressed) -> net Lv.3 (D/G back, emits) -> sat
    // lifted (emits) -> net Lv.3 re-issue (emits).
    jpeq_lite::CrossArbiter arb;
    auto sat_id = [](int ww, int ar) {
      jpeq_lite::SatFields f;
      f.dc = 10; f.ar = ar;
      f.sites.push_back({ww, 430000});
      return jpeq_lite::satelliteIdentity(f);
    };
    auto net_id = [](int level) {
      jpeq_lite::CrossIdentity id;
      id.add(jpeq_lite::weatherSubject(430000, "snow"), "level",
             std::to_string(level));
      return id;
    };
    using jpeq_lite::CrossSource;
    CHECK(arb.offer(CrossSource::kNetwork, net_id(3), false,
                    kEpoch).emit);
    CHECK(arb.offer(CrossSource::kSatellite, sat_id(4, 1), false,
                    kEpoch + 60).emit);       // upgrade to Lv.5
    CHECK(!arb.offer(CrossSource::kNetwork, net_id(5), false,
                     kEpoch + 120).emit);     // same Lv.5 copy
    CHECK(arb.offer(CrossSource::kNetwork, net_id(3), true,
                    kEpoch + 180).emit);      // downgrade back
    CHECK(arb.offer(CrossSource::kSatellite, sat_id(4, 2), true,
                    kEpoch + 240).emit);      // lifted
    CHECK(!arb.offer(CrossSource::kSatellite, sat_id(4, 2), true,
                     kEpoch + 300).emit);     // lifted copy
    CHECK(arb.offer(CrossSource::kNetwork, net_id(3), false,
                    kEpoch + 360).emit);      // re-issue
    // Record rain Lv.4 -> heavy-rain special Lv.5 -> record
    // rain again: each change emits (no retransmission trap).
    jpeq_lite::CrossArbiter arb2;
    auto sat_rain = [](int ww, int ar) {
      jpeq_lite::SatFields f;
      f.dc = 10; f.ar = ar;
      f.sites.push_back({ww, 430000});
      return jpeq_lite::satelliteIdentity(f);
    };
    CHECK(arb2.offer(CrossSource::kSatellite, sat_rain(21, 1),
                     false, kEpoch).emit);
    CHECK(arb2.offer(CrossSource::kSatellite, sat_rain(2, 1),
                     false, kEpoch + 60).emit);
    CHECK(arb2.offer(CrossSource::kSatellite, sat_rain(21, 1),
                     true, kEpoch + 120).emit);
  }

  // ---- net health + failover, ota health gate + quiet condition
  jpeq_lite::SourceHealth health;
  health.recordFailure(kEpoch);
  health.recordFailure(kEpoch);
  health.recordFailure(kEpoch);
  CHECK(health.state() == jpeq_lite::HealthState::kDown);
  CHECK(health.consumeOutageEvent());
  health.recordSuccess(kEpoch + 60);
  CHECK(health.state() == jpeq_lite::HealthState::kDown);  // hysteresis
  health.recordSuccess(kEpoch + 120);
  CHECK(health.state() == jpeq_lite::HealthState::kHealthy);

  jpeqlite::HealthGate ota_gate(
      jpeqlite::kHealthBootOk | jpeqlite::kHealthDictionaryOk, 0, 300000);
  CHECK(ota_gate.tick(1000) == jpeqlite::HealthDecision::kPending);
  ota_gate.observe(jpeqlite::kHealthBootOk | jpeqlite::kHealthDictionaryOk);
  CHECK(ota_gate.tick(2000) == jpeqlite::HealthDecision::kConfirm);
  jpeqlite::QuietInputs quiet;
  quiet.uptime_ms = 60000;  // < 120 s: recent-boot blocker
  CHECK(jpeqlite::quiet_blockers(quiet) == jpeqlite::kQuietRecentBoot);
  quiet.uptime_ms = 180000;
  CHECK(jpeqlite::quiet_blockers(quiet) == 0);

  // Both Backoff classes coexist (different namespaces, no collision).
  jpeq_lite::Backoff net_backoff(3, 30);
  jpeqlite::Backoff ota_backoff(1000, 60000);
  CHECK(net_backoff.nextDelaySec() == 3);
  CHECK(ota_backoff.next_delay_ms(0) == 1000);

  // ---- ota manifest: dictionary entries must be .dict (not .bin).
  // The JPD1 files are therefore distributed as *.dict; see report.
  auto manifest_json = [](const char* path) {
    return std::string(
               "{\"schema\":1,\"version\":\"0.2.0\","
               "\"released_at\":\"2026-12-13T00:00:00Z\","
               "\"min_firmware\":\"0.1.0\",\"files\":[{\"path\":\"") +
           path +
           "\",\"url\":\"https://raw.githubusercontent.com/example/"
           "jpeq-lite/v0.2.0/dcr_dict.dict\","
           "\"sha256\":\"5369e218d3fb362d8ec327a5a0f0e6fdb9e16f062d5bfab72"
           "69fe9b420e5306c\",\"size\":421927,\"kind\":\"dictionary\"}]}";
  };
  jpeqlite::Manifest manifest;
  std::string merr;
  CHECK(jpeqlite::parse_manifest(manifest_json("dict/dcr_dict.dict"),
                                 manifest, merr));
  jpeqlite::ValidateOptions vopt;
  vopt.current_firmware = {0, 1, 0};
  vopt.current_dictionary = {0, 1, 0};
  vopt.max_firmware_size = 0x220000;      // integrated partition slot
  vopt.max_dictionary_total = 1450000;     // integrated generation cap
  CHECK(jpeqlite::validate_manifest(manifest, vopt).empty());
  CHECK(jpeqlite::parse_manifest(manifest_json("dict/dcr_dict.bin"),
                                 manifest, merr));
  CHECK(!jpeqlite::validate_manifest(manifest, vopt).empty());

  CHECK(jpeqlite::sha256_hex(reinterpret_cast<const uint8_t*>("abc"), 3) ==
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

  // ---- ota log ring + latency stats
  jpeqlite::LogRing<16> log;
  log.push(100, jpeqlite::LogLevel::kInfo, 1, "boot");
  CHECK(log.size() == 1 && log.dropped() == 0);
  jpeqlite::LatencyStats stats;
  for (uint32_t us : {10u, 20u, 30u, 40u, 100u}) stats.add_us(us);
  CHECK(stats.median_us() == 30 && stats.p95_us() == 100);

  // ---- mapping audit 2026-12-13 (primary sources on disk)
  {
    jpeq_lite::Renderer renderer(&dcr_dict);
    // Dc1 Pl bitmap: first Pl bit = Pl_1 (Central Hokkaido),
    // last = Pl_80 (other areas); IS-QZSS-DCR-017 Table 4.1.2-10.
    Builder b1 = mt43(1, 1, 12, 8, 5, 10, 0);
    b1.put(80, 5, 8).put(85, 5, 5).put(90, 6, 9)
      .put(96, 9, 40).put(105, 7, 65).put(112, 10, 340).put(126, 4, 7)
      .put(130, 1, 1).put(130 + 79, 1, 1);
    dcr::Mt43 m43;
    CHECK(dcr::decodeMt43(b1.b, m43));
    auto specs = specs_from_mt43(m43, kEpoch);
    CHECK(specs.size() == 1 && specs[0].regions.size() == 2 &&
          specs[0].regions[0] == 1 && specs[0].regions[1] == 80);
    auto lines = renderer.render(specs[0]);
    CHECK(lines[0].find("Central Hokkaido | Other Prefectural") !=
          std::string::npos);
    // Dc12: At 9/1 00:30 UTC, Bt 8/31 21:00 UTC (previous month),
    // Dt=3 forecast, Du=72, W1=0 unknown, W2=55 gust.
    Builder b12 = mt43(3, 12, 9, 1, 0, 30, 0);
    b12.put(53, 5, 31).put(58, 5, 21).put(63, 6, 0)   // Bt
       .put(69, 3, 3).put(80, 7, 72).put(87, 7, 12)   // Dt Du Tn
       .put(94, 4, 1).put(98, 4, 2)                   // Sr Ic
       .put(103, 7, 25).put(123, 8, 130)              // lat/lon deg
       .put(143, 11, 950).put(154, 7, 0).put(161, 7, 55);
    CHECK(dcr::decodeMt43(b12.b, m43));
    int64_t sep_epoch = days_from_civil(2026, 9, 1) * 86400 + 1800;
    specs = specs_from_mt43(m43, sep_epoch);
    CHECK(specs.size() == 1 && specs[0].time &&
          *specs[0].time == "2026/09/01 09:30");  // At JST
    CHECK(specs[0].base_time &&
          *specs[0].base_time == "2026/09/01 06:00");  // Bt JST
    lines = renderer.render(specs[0]);
    CHECK(lines[1].find("Forecast|Base:2026/09/01 06:00 JST|+72h|") !=
          std::string::npos);
    CHECK(lines[1].find("Max Sustained Winds:Unknown(Gust 55m/s)") !=
          std::string::npos);
    // MT44 EX9 prefecture form: Hokkaido+Aomori+Akita (spec
    // appendix example) = 47-bit value 0b10011, then 17 reserved.
    auto mt44 = [](int ex8, uint64_t ex9) {
      dcr::Mt44 m;
      m.a1 = 1; m.a2 = 111; m.a3 = 2; m.a4 = 8; m.a11 = 128;
      m.ex8 = ex8; m.ex9 = ex9;
      return m;
    };
    auto spec = spec_from_mt44(mt44(0, uint64_t(0b10011) << 17), kEpoch);
    CHECK(spec.prefectures ==
          std::vector<int64_t>({1, 2, 5}));
    lines = renderer.render(spec);
    bool saw_pref = false;
    for (auto& l : lines) saw_pref = saw_pref || l == "<<J-ALERT>> HOKKAIDO | AOMORI | AKITA";
    CHECK(saw_pref);
    // EX9 municipality form: Sapporo 1100 (011002 minus check
    // digit) + Aso 43214, then two empty slots.
    uint64_t ex9m = (uint64_t(1100) << 48) | (uint64_t(43214) << 32);
    spec = spec_from_mt44(mt44(1, ex9m), kEpoch);
    CHECK(spec.municipalities ==
          std::vector<int64_t>({1100, 43214}));
    CHECK(spec.prefectures == std::vector<int64_t>({1, 43}));
    lines = renderer.render(spec);
    bool saw_muni = false;
    for (auto& l : lines)
      saw_muni = saw_muni ||
                 l.find("Sapporo City") != std::string::npos;
    CHECK(saw_muni);
    // 2026-12-18 test-telegram audit: A6/A8/A9/A12-A18/EX2-EX7
    // carried through and rendered; A10 code 0 = edition #1.
    dcr::Mt44 lm;
    lm.a1 = 0; lm.a2 = 111; lm.a3 = 1; lm.a4 = 74; lm.a5 = 1;
    lm.a6 = 1; lm.a7 = 500; lm.a8 = 2; lm.a9 = 1; lm.a10 = 0;
    lm.a12 = 40000; lm.a13 = 90000; lm.a14 = 10; lm.a15 = 8;
    lm.a16 = 32; lm.a17 = 0; lm.a18 = 123;
    lm.ex1 = 38201; lm.ex2 = 1; lm.ex3 = 80000; lm.ex4 = 40000;
    lm.ex5 = 9; lm.ex6 = 7; lm.ex7 = 64; lm.vn = 1; lm.test = true;
    auto lspec = spec_from_mt44(lm, kEpoch);
    lines = renderer.render(lspec);
    auto has = [&](const char* sub) {
      for (auto& l : lines) if (l.find(sub) != std::string::npos) return true;
      return false;
    };
    CHECK(has("Instruction library version #1"));
    CHECK(has("Next week"));
    CHECK(has("Hazard duration:"));
    CHECK(has("Instruction library type:"));
    CHECK(has("Target ellipse: centre"));
    CHECK(has("Specific settings:"));
    CHECK(has("Additional area:"));
  }

  // ---- testall (2026-12-14): every pattern through the real
  // rendering pipeline, [[TEST]] on every chunk, " | " delimiter
  // where the form carries one, source tag on the first line,
  // chunks <= 200 bytes, below real traffic, LoRa-only.
  {
    Pipeline tpipe(&dcr_dict, &jpeq_dict);
    const int64_t t_epoch =
        days_from_civil(2026, 12, 13) * 86400 - 9 * 3600 + 5 * 3600 +
        35 * 60;  // 2026/12/13 05:35 JST
    // Sample of the sketch's build_test_message("[[SCH_TX]]", ...)
    // status form (unchanged shape, "|" separators, no tag).
    const char* sch_tx =
        "[[SCH_TX]] <ALL WORKING>|LoRa:ACTIVE|MQTT:ACTIVE|"
        "Discord:ACTIVE|FETCH:ACTIVE|SATELLITE:ACTIVE|"
        "EQ Intensity:EEW \xe2\x89\xa5 3, EQ \xe2\x89\xa5 "
        "1|TSUNAMI WR:ACTIVE|MEGAQUAKE:ACTIVE|WEATHER WR:Lv."
        "\xe2\x89\xa5 3|J-ALERT:ACTIVE";
    auto patterns = build_test_all_patterns(
        tpipe.renderer(), tpipe.net_renderer(), sch_tx, t_epoch);
    const char* kNames[] = {
        "DC1-EEW", "DC1-CANCEL", "DC2-HYPOCENTER", "DC3-INTENSITY",
        "DC4-NANKAI", "DC5-TSUNAMI", "DC5-LIFTED", "DC6-NW-PACIFIC",
        "DC8-VOLCANO-ASO", "DC8-CORRECTION", "DC9-ASHFALL",
        "DC10-WEATHER-SPECIAL", "DC10-RECORD-RAIN", "DC11-FLOOD",
        "DC12-TYPHOON", "DC14-MARINE", "MT43-TEST-RC7",
        "MT44-J-ALERT-MISSILE", "MT44-L-ALERT-FLOOD",
        "MT44-TEST-A1-0", "NET-EEW", "NET-EARTHQUAKE", "NET-WEATHER",
        "NET-TYPHOON", "NET-SCH-TX"};
    CHECK(patterns.size() == 25);
    std::vector<int> offered;
    int total_chunks = 0;
    for (size_t i = 0; i < patterns.size(); ++i) {
      CHECK(patterns[i].name == kNames[i]);
      CHECK(!patterns[i].lines.empty());
      int n = tpipe.offer_test_pattern(patterns[i].lines,
                                       patterns[i].source_tag,
                                       /*run=*/1, static_cast<int>(i),
                                       t_epoch);
      CHECK(n > 0);
      offered.push_back(n);
      total_chunks += n;
    }
    CHECK(static_cast<int>(tpipe.queue_size()) == total_chunks);
    // Pop in order (one priority, FIFO) and verify per pattern.
    double pacing_ms_total = 0;
    double airtime_ms_total = 0;
    int popped = 0;
    for (size_t i = 0; i < patterns.size(); ++i) {
      std::string joined;
      for (int c = 0; c < offered[i]; ++c) {
        auto chunk = tpipe.pop();
        CHECK(chunk.has_value());
        if (!chunk) break;
        ++popped;
        CHECK(chunk->test_run == 1);
        CHECK(chunk->test_pattern == static_cast<int>(i));
        // Below every real-traffic priority (DM 90 included):
        // real traffic overtakes the test, kind stays normal so
        // normal pacing applies.
        CHECK(chunk->priority == 95);
        CHECK(chunk->kind == jpeq_lite::SendKind::kNormal);
        CHECK(chunk->lora_only && chunk->discord_skip);
        CHECK(chunk->text.size() <= 200);
        CHECK(chunk->text.rfind("[[TEST]]", 0) == 0);
        if (patterns[i].name != "DC4-NANKAI")
          CHECK(!jpeq_lite::contains_japanese(chunk->text));
        if (c == 0)
          std::printf("  testall %-22s chunks=%d  %s\n",
                      patterns[i].name.c_str(), offered[i],
                      chunk->text.c_str());
        joined += chunk->text;
        joined += "\n";
        // Airtime estimate (sx1262_cmds.hpp airtime_ms, SF11 /
        // BW250 / CR4/5 / preamble 16; payload = text + 16-byte
        // mesh header + ~13-byte Data protobuf overhead).
        {
          double payload = chunk->text.size() + 29;
          double tsym = 2048.0 / 250.0;
          double num = 8.0 * payload - 44.0 + 44.0;
          double syms = 8.0 + std::ceil(num / 44.0) * 5.0;
          airtime_ms_total += (16.0 + 4.25) * tsym + syms * tsym;
        }
        // Normal pacing after this chunk (routing.hpp): 5 s split
        // gap inside a line group, 8 s tail after it.
        if (popped < total_chunks)
          pacing_ms_total +=
              (chunk->chunk_index + 1 < chunk->chunk_count) ? 5000
                                                            : 8000;
      }
      if (patterns[i].delimiter_expected)
        CHECK(joined.find("|") != std::string::npos);
      if (!patterns[i].source_tag.empty())
        CHECK(joined.find(" [" + patterns[i].source_tag + "]") !=
              std::string::npos);
      if (patterns[i].name == "DC4-NANKAI")
        CHECK(joined.find("Japanese original") !=
              std::string::npos);
      if (patterns[i].name == "NET-SCH-TX") {
        // Status form unchanged after the [[TEST]] prefix.
        CHECK(joined.rfind("[[TEST]] [[SCH_TX]] ", 0) == 0);
        CHECK(joined.find("|LoRa:") != std::string::npos);
      }
      if (patterns[i].name == "DC14-MARINE")
        CHECK(joined.find("[MW] <Lv.3> Storm: ") !=
              std::string::npos);
      if (patterns[i].name == "DC12-TYPHOON")
        CHECK(joined.find("EXAMPLE|") != std::string::npos);
      if (patterns[i].name == "NET-TYPHOON")
        // Net separators spaced (2026-12-17); SCH_TX excepted.
        CHECK(joined.find("EXAMPLE | ") != std::string::npos);
    }
    CHECK(popped == total_chunks);
    CHECK(tpipe.queue_size() == 0);
    std::printf("  testall total: %zu patterns, %d chunks, "
                "pacing gaps %.1f s + airtime ~%.1f s = ~%.1f min\n",
                patterns.size(), total_chunks,
                pacing_ms_total / 1000.0, airtime_ms_total / 1000.0,
                (pacing_ms_total + airtime_ms_total) / 60000.0);
    // Dedup bypass: the same pattern offered twice at the same
    // epoch queues both times (a repeated testall run transmits).
    int a = tpipe.offer_test_pattern(patterns[0].lines, "DCR", 2, 0,
                                     t_epoch);
    int b = tpipe.offer_test_pattern(patterns[0].lines, "DCR", 2, 0,
                                     t_epoch);
    CHECK(a > 0 && b == a);
    // Abort/stop removal drops exactly the run's queued chunks.
    CHECK(tpipe.remove_test_run(2) == a + b);
    CHECK(tpipe.queue_size() == 0);
    CHECK(tpipe.remove_test_run(2) == 0);
  }

  // ---- Discord grouping per warning/report ID (YNGMT
  // 2026-12-14, Python form): EEW (dc1) body+map URL = one post,
  // EQ (dc2) all lines = one post, every other category posts
  // per line, and separate reports never merge into one post.
  {
    Pipeline dpipe(&dcr_dict, &jpeq_dict);
    auto discord_posts = [&dpipe]() {
      std::vector<std::string> posts;
      while (auto item = dpipe.pop()) {
        if (item->discord_skip) continue;
        posts.push_back(item->discord_text.empty() ? item->text
                                                   : item->discord_text);
      }
      return posts;
    };
    auto offer = [&dpipe](int dc, std::vector<std::string> lines,
                          const char* subject) {
      jpeq_lite::NetMessage m;
      m.dc = dc;
      m.subject_key = subject;
      m.content_key = std::string(subject) + "|c";
      for (auto& l : lines) m.lines.push_back({l, 4});
      return dpipe.offer_network_message(m, 1797220000);
    };
    offer(1, {"[EEW #1] body", "[EEW #1] Epicenter Map URL https://x"},
          "eew|1");
    auto p1 = discord_posts();
    CHECK(p1.size() == 1);
    CHECK(p1[0].find("body") != std::string::npos &&
          p1[0].find("Map URL") != std::string::npos);
    offer(2, {"[[EQ]] head", "[EQ] body", "[EQ] Epicenter Map URL https://x"},
          "eq|1");
    auto p2 = discord_posts();
    CHECK(p2.size() == 1);
    CHECK(p2[0].find("head") != std::string::npos &&
          p2[0].find("Map URL") != std::string::npos);
    // Weather warning ID A: header/body/URL are separate posts,
    // exactly as Python _send_discord per line.
    offer(10, {"[[WEATHER WR]] head", "[WX] <Lv.3> Area A",
               "[WX] Warning Info URL https://x"},
          "wx|A");
    auto p3 = discord_posts();
    CHECK(p3.size() == 3);
    // A second warning ID is its own post(s), never merged with A.
    offer(10, {"[WX] <Lv.3> Area B"}, "wx|B");
    auto p4 = discord_posts();
    CHECK(p4.size() == 1);
    CHECK(p4[0].find("Area B") != std::string::npos &&
          p4[0].find("Area A") == std::string::npos);
  }

  std::printf("combined host test: %d passed, %d failed\n", g_pass, g_fail);
  std::printf("counters: frames=%llu exact_dup=%llu queued_chunks=%llu "
              "guard_replacements=%llu\n",
              (unsigned long long)pipe.counters().satellite_frames,
              (unsigned long long)pipe.counters().exact_duplicates,
              (unsigned long long)pipe.counters().queued_chunks,
              (unsigned long long)pipe.counters().guard_replacements);
  return g_fail ? 1 : 0;
}

// requirements_test.cpp -- YNGMT's explicit requirements (2026-12-13):
//
//   1. 警報レベルのダウングレード、アップグレードに対応
//      Warning-level upgrade AND downgrade are both transmitted as
//      changes; a downgrade is information, not a duplicate.
//   2. 衛星かネットかどちらか早いほうを採用し送信する
//      Whichever arrives first, satellite or network, is adopted and
//      transmitted; the later copy of the same report is not sent
//      (2026-12-13 order, applied to every category in the
//      pipeline, volcano included).
//   3. 重複送信は禁止
//      Duplicate transmission is prohibited: the later copy of the
//      same report never sends -- cross-path duplicates, repeated
//      satellite cycles, restart re-sends.  Upgrades, downgrades and
//      cancellations are not duplicates and must flow.
//
// Build & run: firmware/run_requirements_test.sh
// Argument: <dcr_dict.bin>

#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

#include "dcr_link.hpp"
#include "jpeq_lite/dictionary.hpp"
#include "jpeq_lite/weather_state.h"
#include "pipeline.hpp"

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
  std::snprintf(head, sizeof(head), "DCR1,1,%u,%lld,%d,%d,%X,",
                seq, (long long)epoch, svid, mt, flags);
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

// Dc8 volcano frame (Mt. Aso 503) with warning code dw at bits 69..75.
static dcr::Frame volcano_frame(int dw, int it, uint32_t seq, int64_t epoch) {
  Builder bd = mt43(2, 8, 12, 8, 5, 10, it);
  bd.put(50, 3, 0).put(53, 5, 8).put(58, 5, 5).put(63, 6, 10)
    .put(69, 7, dw).put(76, 12, 503)
    .put(88, 23, 4321400).put(111, 23, 4342800).put(134, 23, 4343300);
  dcr::Frame f;
  dcr::parseLine(dcr1_line(bd, 43, seq, epoch, 56, 0), f);
  return f;
}

// Dc1 EEW frame; content key "dc1|8/5:9|ep906|ma65|ul7".
static dcr::Frame eew_frame(uint32_t seq, int64_t epoch) {
  Builder bd = mt43(1, 1, 12, 8, 5, 10, 0);
  bd.put(80, 5, 8).put(85, 5, 5).put(90, 6, 9)
    .put(96, 9, 40).put(105, 7, 65).put(112, 10, 906)
    .put(122, 4, 0).put(126, 4, 7);
  dcr::Frame f;
  dcr::parseLine(dcr1_line(bd, 43, seq, epoch, 56, 0), f);
  return f;
}

static jpeq_lite::AreaObservation obs(uint32_t area, std::vector<int> kinds,
                                       int64_t report) {
  jpeq_lite::AreaObservation o;
  o.areaCode = area;
  o.kindCodes = std::move(kinds);
  o.reportEpoch = report;
  return o;
}

int main(int argc, char** argv) {
  if (argc < 2) {
    std::printf("usage: requirements_test <dcr_dict.bin>\n");
    return 2;
  }
  using namespace jpeq_lite_integration;
  const int64_t kEpoch =
      days_from_civil(2026, 12, 8) * 86400 + 5 * 3600 + 10 * 60;
  auto dcr_bytes = read_file(argv[1]);
  jpeq_lite::Dictionary dcr_dict;
  std::string err;
  CHECK(dcr_dict.load(dcr_bytes.data(), dcr_bytes.size(), true, &err));

  // ===== Requirement 1: upgrade and downgrade both transmitted =====
  {
    // Weather (network state table): warning -> urgent -> warning.
    jpeq_lite::WeatherStateTable w;
    const uint32_t kTokyo = 130010;
    CHECK(w.apply({obs(kTokyo, {3}, 1000)}, 1000));
    CHECK(w.collectSendable(1000).size() == 1);          // initial send
    CHECK(w.apply({obs(kTokyo, {43}, 1060)}, 1060));
    auto up = w.collectSendable(1060);
    CHECK(up.size() == 1 && up[0].upgrade);               // upgrade sent
    CHECK(w.apply({obs(kTokyo, {3}, 1120)}, 1120));
    auto down = w.collectSendable(1120);
    CHECK(down.size() == 1 && down[0].maxLevel == 3);     // downgrade sent
    auto lifted = w.collectLifted(1200, 1120);
    CHECK(lifted.size() == 1 && lifted[0].second[0].downgrade &&
          lifted[0].second[0].newCode &&
          *lifted[0].second[0].newCode == 3);             // downgrade notice
    // Unchanged re-poll after downgrade: nothing (not a change).
    CHECK(w.apply({obs(kTokyo, {3}, 1180)}, 1180));
    CHECK(w.collectSendable(1180).empty());
  }
  {
    // Satellite volcano: warning-code change either direction emits.
    Pipeline pipe(&dcr_dict);
    CHECK(pipe.offer_satellite_frame(volcano_frame(52, 0, 1, kEpoch),
                                     kEpoch) == OfferResult::kQueued);
    while (pipe.pop()) {}
    CHECK(pipe.offer_satellite_frame(volcano_frame(53, 0, 2, kEpoch + 600),
                                     kEpoch + 600) ==
          OfferResult::kQueued);                          // upgrade sent
    while (pipe.pop()) {}
    CHECK(pipe.offer_satellite_frame(volcano_frame(52, 0, 3, kEpoch + 1200),
                                     kEpoch + 1200) ==
          OfferResult::kQueued);                          // downgrade sent
    while (pipe.pop()) {}
    // Cancellation (It=2) always flows.
    CHECK(pipe.offer_satellite_frame(volcano_frame(52, 2, 4, kEpoch + 1800),
                                     kEpoch + 1800) == OfferResult::kQueued);
    while (pipe.pop()) {}
  }

  // ===== Requirement 2: first arrival wins, both orders =====
  {
    // EEW satellite first, network copy second -> network suppressed.
    Pipeline pipe(&dcr_dict);
    CHECK(pipe.offer_satellite_frame(eew_frame(1, kEpoch), kEpoch) ==
          OfferResult::kQueued);
    while (pipe.pop()) {}
    CHECK(pipe.offer_network_report(1, "dc1|8/5:9|ep906|ma65|ul7", false,
                                    "[EEW] network copy",
                                    jpeq_lite::priority::kUrgent,
                                    kEpoch + 5, false,
                                    "dc1|8/5:9|ep906") ==
          OfferResult::kSuppressedArbiter);
    CHECK(pipe.queue_size() == 0);
  }
  {
    // EEW network first, satellite copy second -> satellite suppressed.
    Pipeline pipe(&dcr_dict);
    CHECK(pipe.offer_network_report(1, "dc1|8/5:9|ep906|ma65|ul7", false,
                                    "[EEW] network first",
                                    jpeq_lite::priority::kUrgent,
                                    kEpoch, false,
                                    "dc1|8/5:9|ep906") ==
          OfferResult::kQueued);
    while (pipe.pop()) {}
    CHECK(pipe.offer_satellite_frame(eew_frame(1, kEpoch + 5),
                                     kEpoch + 5) ==
          OfferResult::kSuppressedArbiter);
    CHECK(pipe.queue_size() == 0);
    // A changed-scale follow-up (new key) still emits from either path.
    CHECK(pipe.offer_network_report(1, "dc1|8/5:9|ep906|ma68|ul7", false,
                                    "[EEW] revised scale",
                                    jpeq_lite::priority::kUrgent,
                                    kEpoch + 30, false,
                                    "dc1|8/5:9|ep906") ==
          OfferResult::kQueued);
    while (pipe.pop()) {}
  }
  {
    // Volcano first-arrival: network first is adopted, the
    // satellite copy of the same report is suppressed, and later
    // copies of either path are duplicates.
    Pipeline pipe(&dcr_dict);
    dcr::Mt43 m;
    dcr::Frame vf = volcano_frame(52, 0, 1, kEpoch);
    CHECK(dcr::decodeMt43(vf.raw, m));
    std::string key = dcr::contentKey(m);
    std::string subj = dcr::subjectKey(m);
    CHECK(pipe.offer_network_report(8, key, false, "[[VOLCANO WR]] net",
                                    jpeq_lite::priority::kNormalWeather,
                                    kEpoch, false, subj) ==
          OfferResult::kQueued);
    while (pipe.pop()) {}
    CHECK(pipe.offer_satellite_frame(vf, kEpoch + 5) ==
          OfferResult::kSuppressedArbiter);               // sat copy dup
    while (pipe.pop()) {}
    CHECK(pipe.offer_network_report(8, key, false, "[[VOLCANO WR]] net2",
                                    jpeq_lite::priority::kNormalWeather,
                                    kEpoch + 600, false, subj) ==
          OfferResult::kSuppressedArbiter);               // net copy dup
    CHECK(pipe.offer_satellite_frame(volcano_frame(52, 0, 2, kEpoch + 900),
                                     kEpoch + 900) !=
          OfferResult::kQueued);                          // sat repeat dup
    CHECK(pipe.queue_size() == 0);
  }

  // ===== Requirement 3: duplicate transmission prohibited =====
  {
    // Repeated satellite cycles: same report five times, sent once.
    Pipeline pipe(&dcr_dict);
    int queued = 0;
    for (int i = 0; i < 5; ++i) {
      auto r = pipe.offer_satellite_frame(
          volcano_frame(52, 0, 10 + i, kEpoch + i * 4), kEpoch + i * 4);
      if (r == OfferResult::kQueued) ++queued;
    }
    CHECK(queued == 1);
    int chunks = 0;
    while (pipe.pop()) ++chunks;
    CHECK(chunks >= 1);
    CHECK(pipe.counters().exact_duplicates == 4);
  }
  {
    // Restart: active warnings seeded without send are not re-sent;
    // a change after restart still flows.
    jpeq_lite::WeatherStateTable w;
    const uint32_t a = 130010, b = 140010;
    w.seedWithoutSend({obs(a, {3}, 2000), obs(b, {6}, 2000)}, 2000);
    CHECK(w.apply({obs(a, {3}, 2060), obs(b, {6}, 2060)}, 2060));
    CHECK(w.collectSendable(2060).empty());               // no re-send
    CHECK(w.pendingLiftedCount() == 0);
    CHECK(w.apply({obs(a, {43}, 2120), obs(b, {6}, 2120)}, 2120));
    CHECK(w.collectSendable(2120).size() == 1);           // upgrade flows
  }
  {
    // Identical network text inside the 15 s window: sent once.
    Pipeline pipe(&dcr_dict);
    CHECK(pipe.offer_network_text("[[WX]] same text",
                                  jpeq_lite::priority::kNormalWeather,
                                  kEpoch) == 1);
    CHECK(pipe.offer_network_text("[[WX]] same text",
                                  jpeq_lite::priority::kNormalWeather,
                                  kEpoch + 5) == 0);
  }

  std::printf("requirements: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail == 0 ? 0 : 1;
}

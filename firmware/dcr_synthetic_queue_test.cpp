// dcr_synthetic_queue_test.cpp -- synthetic $DCR1 (UDP) / $QZQSM
// (UART) injection check WITHOUT any LoRa/MQTT/Discord transmission.
//
// The three frames are byte-identical to firmware/dcr_inject.py
// (aso = MT43 Dc8 volcano, ash = MT43 Dc9 ashfall, jalert = MT44
// J-ALERT; all Training/Test class: Rc=7 / A1=0, flags bit0 set).
// Each is offered to a fresh host Pipeline (the same portable code
// the sketch runs: parseLine -> dedup -> arbiter -> spec -> render
// -> guard -> split -> PrioritySendQueue) once in $DCR1 form and
// once in $QZQSM form.  The queue is then inspected and drained on
// the host: the drained chunk count is exactly the number of sends
// a live injection would have caused, and nothing is transmitted.
//
// A fourth check offers the same frame via both transports to one
// Pipeline: the second copy must be exact-dup suppressed, so wiring
// UDP and UART at once cannot double-send.
//
// Build & run: firmware/run_dcr_synthetic_queue_test.sh
// Arguments: <dcr_dict.bin> <jpeq_dict.bin>

#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

#include "dcr_link.hpp"
#include "jpeq_lite/dictionary.hpp"
#include "pipeline.hpp"

static int g_pass = 0, g_fail = 0;
#define CHECK(cond)                                                     \
  do {                                                                  \
    if (cond) { ++g_pass; } else {                                      \
      ++g_fail;                                                         \
      std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);       \
    }                                                                   \
  } while (0)

using namespace jpeq_lite_integration;

static std::vector<uint8_t> read_file(const char* path) {
  std::ifstream in(path, std::ios::binary);
  return std::vector<uint8_t>(std::istreambuf_iterator<char>(in),
                              std::istreambuf_iterator<char>());
}

// $QZQSM,<svid>,<hex63>*<XOR> carrying the same 250 bits as a $DCR1
// line (the UART tap form; SPRESENSE Serial2 emits exactly this).
static std::string qzqsm_of(const std::string& dcr1, int svid) {
  size_t comma = dcr1.rfind(',');
  size_t star = dcr1.rfind('*');
  std::string hex = dcr1.substr(comma + 1, star - comma - 1);
  std::string body = "QZQSM," + std::to_string(svid) + "," + hex;
  uint8_t cs = 0;
  for (char c : body) cs ^= static_cast<uint8_t>(c);
  char tail[8];
  std::snprintf(tail, sizeof(tail), "*%02X", cs);
  return "$" + body + tail;
}

struct Pattern {
  const char* name;
  const char* dcr1;  // verbatim dcr_inject.py output, epoch fixed
  int svid;
  int mt;
  const char* expect;  // substring the rendered text must contain
};

int main(int argc, char** argv) {
  if (argc < 3) {
    std::printf("usage: dcr_synthetic_queue_test <dcr_dict.bin> "
                "<jpeq_dict.bin>\n");
    return 2;
  }
  // 2026-12-13 15:40 UTC = 2026-12-14 00:40 JST, the frames' At.
  const int64_t kEpoch = 1797176400LL;

  auto dcr_bytes = read_file(argv[1]);
  auto jpeq_bytes = read_file(argv[2]);
  jpeq_lite::Dictionary dcr_dict, jpeq_dict;
  std::string err;
  CHECK(dcr_dict.load(dcr_bytes.data(), dcr_bytes.size(), true, &err));
  CHECK(jpeq_dict.load(jpeq_bytes.data(), jpeq_bytes.size(), true, &err));

  const Pattern patterns[] = {
      {"aso-volcano",
       "$DCR1,1,9001,1797176400,56,43,1,"
       "9AAFC635F400035F4341F783E0F109104212302000000000000000100000000"
       "*3714",
       56, 43, "Aso"},
      {"aso-ashfall",
       "$DCR1,1,9002,1797176400,56,43,1,"
       "9AAFCE35F400035F423EE4C1F07800000000000000000000000000100000000"
       "*9BD8",
       56, 43, "Aso"},
      {"jalert-test",
       "$DCR1,1,9003,1797176400,57,44,1,"
       "9AB0000DE251800004010000000000000000056000000000000000100000000"
       "*2435",
       57, 44, "J-ALERT"},
  };

  int total_would_send = 0;
  for (const auto& p : patterns) {
    for (int transport = 0; transport < 2; ++transport) {
      const char* tname = transport == 0 ? "UDP-$DCR1" : "UART-$QZQSM";
      std::string line =
          transport == 0 ? p.dcr1 : qzqsm_of(p.dcr1, p.svid);
      Pipeline pipe(&dcr_dict);  // fresh: no dedup carry-over
      dcr::Frame f;
      bool parsed = dcr::parseLine(line, f);
      CHECK(parsed);
      CHECK(f.mt == p.mt);
      // $DCR1 carries the test flag in its envelope; $QZQSM has no
      // envelope flags, so test-ness there comes from the bits
      // themselves (Rc=7 / A1=0) at render time -- the [[TEST]]
      // check on every drained chunk below covers both.
      if (transport == 0) CHECK(dcr::isTestFlag(f));
      else CHECK(f.flags == 0);
      OfferResult r = pipe.offer_satellite_frame(f, kEpoch);
      CHECK(r == OfferResult::kQueued);
      size_t queued = pipe.queue_size();
      CHECK(queued >= 1);
      std::printf("[%s %s] parse=ok mt=%d envelope_test=%d "
                  "offer=QUEUED queue_chunks=%zu\n",
                  p.name, tname, f.mt, dcr::isTestFlag(f) ? 1 : 0,
                  queued);
      bool saw_expect = false;
      int drained = 0;
      while (auto item = pipe.pop()) {
        ++drained;
        saw_expect =
            saw_expect ||
            item->text.find(p.expect) != std::string::npos;
        CHECK(item->text.find("[[TEST]]") != std::string::npos);
        CHECK(!jpeq_lite::contains_japanese(item->text));
        std::printf("  would-send chunk prio=%d bytes=%zu: %s\n",
                    item->priority, item->text.size(),
                    item->text.c_str());
      }
      CHECK(saw_expect);
      CHECK(drained == static_cast<int>(queued));
      CHECK(pipe.queue_size() == 0);
      total_would_send += drained;
    }
  }

  // Both transports into ONE pipeline: second copy suppressed.
  {
    Pipeline pipe(&dcr_dict);
    dcr::Frame f;
    CHECK(dcr::parseLine(patterns[0].dcr1, f));
    CHECK(pipe.offer_satellite_frame(f, kEpoch) ==
          OfferResult::kQueued);
    while (pipe.pop()) {}
    CHECK(dcr::parseLine(qzqsm_of(patterns[0].dcr1, patterns[0].svid),
                         f));
    OfferResult r = pipe.offer_satellite_frame(f, kEpoch + 4);
    CHECK(r == OfferResult::kSuppressedExactDup);
    CHECK(pipe.queue_size() == 0);
    std::printf("[both-transports] second copy offer=%d queue=0 "
                "(exact-dup suppressed)\n",
                static_cast<int>(r));
  }

  std::printf("total would-send chunks across 3 patterns x 2 "
              "transports (fresh pipeline each): %d; transmitted: 0\n",
              total_would_send);
  std::printf("%d passed, %d failed\n", g_pass, g_fail);
  return g_fail == 0 ? 0 : 1;
}

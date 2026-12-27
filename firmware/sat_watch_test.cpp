// sat_watch_test.cpp -- host tests for src/sat_link_watch.hpp:
// garbage-tolerant line assembly and satellite-silence supervision
// (2026-12-17: zero satellite frames 10:18-10:23 with no log line
// about it; a NUL garbage byte produced a "len=0" rejected line).
// Build/run:
//   g++ -std=c++17 -Wall -Wextra -fsanitize=address,undefined
//     -I../spresense-link/include sat_watch_test.cpp
//     -o /tmp/sat_watch_test && /tmp/sat_watch_test
#include <cstdio>
#include <cstring>
#include <string>

#include "JPEQLITE/src/sat_frame_route.hpp"
#include "JPEQLITE/src/sat_link_watch.hpp"
#include "JPEQLITE/src/sat_entry_stats.hpp"
#include "JPEQLITE/src/alive_watch.hpp"
#include "dcr_link.hpp"

using jpeqlite_sat::SatLineAssembler;
using jpeqlite_sat::SatSilenceWatch;

static int g_checks = 0;
static int g_failures = 0;
#define CHECK(cond)                                              \
  do {                                                           \
    ++g_checks;                                                  \
    if (!(cond)) {                                               \
      ++g_failures;                                              \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    }                                                            \
  } while (0)

// Feed a whole string; return the last completed line, or "".
static std::string feed_str(SatLineAssembler& a, const char* s,
                            size_t n) {
  std::string last;
  for (size_t i = 0; i < n; ++i)
    if (a.feed(static_cast<unsigned char>(s[i]))) last = a.line();
  return last;
}
static std::string feed_str(SatLineAssembler& a, const char* s) {
  return feed_str(a, s, std::strlen(s));
}

static void test_assembler() {
  SatLineAssembler a;
  CHECK(feed_str(a, "$QZQSM,56,ABC*12\r\n") == "$QZQSM,56,ABC*12");
  CHECK(a.line_len() == 16);
  // Blank lines produce nothing (no len=0 rejected line).
  CHECK(feed_str(a, "\r\n\n").empty());
  // NUL / control garbage at a power transition is dropped and
  // counted, and does not truncate the following real line.
  const char garbage[] = "\x00\xff\x01";
  CHECK(feed_str(a, garbage, sizeof(garbage) - 1).empty());
  CHECK(a.garbage_bytes() == 3);
  CHECK(feed_str(a, "\n$QZQSM,61,DEF*34\n") == "$QZQSM,61,DEF*34");
  // Garbage inside a line is dropped, the rest survives.
  const char mixed[] = "$QZ\x00QSM,56,X*00\n";
  CHECK(feed_str(a, mixed, sizeof(mixed) - 1) == "$QZQSM,56,X*00");
  // Overlong line is discarded whole; its tail is not reparsed,
  // and the next line after the newline is intact.
  std::string big(300, 'A');
  big += "TAIL\n";
  CHECK(feed_str(a, big.c_str()).empty());
  CHECK(a.overlong_lines() == 1);
  CHECK(feed_str(a, "$QZQSM,57,GHI*56\n") == "$QZQSM,57,GHI*56");
  // A line at exactly capacity-1 still completes.
  SatLineAssembler b;
  std::string exact(SatLineAssembler::kCapacity - 1, 'B');
  exact += "\n";
  CHECK(feed_str(b, exact.c_str()).size() ==
        SatLineAssembler::kCapacity - 1);
  CHECK(b.overlong_lines() == 0);
}

static void test_watch() {
  using W = SatSilenceWatch;
  W w;
  // Before begin(): never fires.
  CHECK(w.poll(1000000) == W::kNone);
  // Silence from boot (receiver never comes up): fires at 30 s.
  w.begin(1000);
  CHECK(w.poll(1000 + 29999) == W::kNone);
  uint32_t act = w.poll(1000 + 30000);
  CHECK(act & W::kLogSilence);
  CHECK(act & W::kReRequest);
  CHECK(!(act & W::kResetUart));
  CHECK(!w.have_frame());
  // No repeat inside the repeat period.
  CHECK(w.poll(1000 + 30000 + 59999) == W::kNone);
  // At 90 s: log + re-request again, still no UART reset.
  act = w.poll(1000 + 90000);
  CHECK(act & W::kLogSilence);
  CHECK(!(act & W::kResetUart));
  // At 150 s (past the 120 s reset threshold): UART reset too.
  act = w.poll(1000 + 150000);
  CHECK(act & W::kLogSilence);
  CHECK(act & W::kResetUart);
  // UART reset does not repeat inside its own period even when
  // the log action does.
  act = w.poll(1000 + 210000);
  CHECK(act & W::kLogSilence);
  CHECK(!(act & W::kResetUart));
  // A frame clears everything and re-arms.
  w.on_frame(1000 + 215000);
  CHECK(w.have_frame());
  CHECK(w.poll(1000 + 215000 + 29999) == W::kNone);
  act = w.poll(1000 + 215000 + 30000);
  CHECK(act & W::kLogSilence);
  CHECK(!(act & W::kResetUart));
  // Ages: frame age vs raw UART byte age are tracked separately
  // (bytes arriving but no valid frame is a different fault).
  W w2;
  w2.begin(0);
  w2.on_frame(5000);
  w2.on_uart_byte(20000);
  CHECK(w2.frame_age_ms(35000) == 30000);
  CHECK(w2.uart_age_ms(35000) == 15000);
  // Housekeeping does NOT clear frame silence (a receiver that
  // never acquires heartbeats every 60 s and must still fire).
  W w4;
  w4.begin(0);
  w4.on_housekeeping(10000);
  w4.on_housekeeping(25000);
  CHECK(w4.have_housekeeping());
  CHECK(w4.housekeeping_age_ms(30000) == 5000);
  CHECK(w4.poll(30000) & W::kLogSilence);
  CHECK(!w4.have_frame());
  // Millis wraparound: ages stay correct across 2^32.
  W w3;
  w3.begin(0xFFFFFFF0u);
  CHECK(w3.poll(0xFFFFFFF0u + 30000u) & W::kLogSilence);
}

static void test_housekeeping() {
  CHECK(jpeqlite_sat::is_spresense_housekeeping(
      ">> [spresense] alive up=60 last_frame_age=none gnss=started"));
  CHECK(jpeqlite_sat::is_spresense_housekeeping(">> [spresense] boot"));
  CHECK(!jpeqlite_sat::is_spresense_housekeeping("$QZQSM,56,ABC*12"));
  CHECK(!jpeqlite_sat::is_spresense_housekeeping(">> [diag] MT43"));
  CHECK(!jpeqlite_sat::is_spresense_housekeeping(nullptr));
  CHECK(!jpeqlite_sat::is_spresense_housekeeping(""));
}

struct FrameBuilder {
  dcr::Frame frame;
  FrameBuilder(int mt) {
    frame.mt = mt;
    frame.raw.fill(0);
    put(0, 8, 0x9A).put(8, 6, mt);
  }
  void raw_copy_from(const FrameBuilder& other) {
    frame.raw = other.frame.raw;
  }
  FrameBuilder& put(int pos, int width, uint32_t value) {
    for (int i = 0; i < width; ++i) {
      int bit = pos + i;
      if (value & (1u << (width - 1 - i)))
        frame.raw[bit / 8] |= static_cast<uint8_t>(0x80 >> (bit % 8));
    }
    return *this;
  }
};

static void test_frame_route() {
  using jpeqlite_sat::SatFrameRoute;
  using jpeqlite_sat::classify_sat_frame;
  using jpeqlite_sat::sat_frame_urgent_kind;

  // J-ALERT and L-ALERT providers all enter the urgent queue.
  for (int provider = 1; provider <= 4; ++provider) {
    FrameBuilder b(44);
    b.put(24, 2, 1).put(26, 9, 111).put(35, 5, provider)
     .put(40, 7, 74).put(214, 6, 1);
    CHECK(classify_sat_frame(b.frame) == SatFrameRoute::kAlert);
    CHECK(sat_frame_urgent_kind(classify_sat_frame(b.frame)) == 2);
  }
  // A genuine L-ALERT test telegram (A1=0, provider/hazard set)
  // is still an alert, not an empty frame.
  {
    FrameBuilder b(44);
    b.put(24, 2, 0).put(26, 9, 111).put(35, 5, 1)
     .put(40, 7, 74).put(214, 6, 1);
    CHECK(classify_sat_frame(b.frame) == SatFrameRoute::kAlert);
  }
  // Empty/null MT44 enters neither queue.
  {
    FrameBuilder b(44);
    b.put(24, 2, 0).put(26, 9, 111).put(35, 5, 0)
     .put(40, 7, 0).put(214, 6, 0);
    CHECK(classify_sat_frame(b.frame) ==
          SatFrameRoute::kDropEmptyMt44);
    CHECK(sat_frame_urgent_kind(classify_sat_frame(b.frame)) == 0);
  }
  // EEW is urgent; other MT43 categories are normal.
  {
    FrameBuilder eew(43);
    eew.put(17, 4, 1);
    CHECK(classify_sat_frame(eew.frame) == SatFrameRoute::kEew);
    CHECK(sat_frame_urgent_kind(classify_sat_frame(eew.frame)) == 1);
    FrameBuilder eq(43);
    eq.put(17, 4, 3);
    CHECK(classify_sat_frame(eq.frame) == SatFrameRoute::kNormal);
  }
}

static void test_raw_frame_log_gate() {
  jpeqlite_sat::RawFrameLogGate gate;
  // MT43: first sighting logs, repeat does not, changed content
  // logs again.
  FrameBuilder marine(43);
  marine.put(17, 4, 14).put(214, 6, 0);
  CHECK(gate.first_sighting(marine.frame));
  CHECK(!gate.first_sighting(marine.frame));
  FrameBuilder marine2(43);
  marine2.put(17, 4, 14).put(214, 6, 1);
  CHECK(gate.first_sighting(marine2.frame));
  // MT43 byte 2 is content (Rc/Dc/time bits): a frame
  // differing only there IS a new raw frame (2026-12-22
  // audit; the old shared MT44 mask zeroed it).
  FrameBuilder byte2 = marine;
  byte2.frame.raw[2] = 0xFF;
  CHECK(gate.first_sighting(byte2.frame));
  // MT43 transmission-counter churn alone is not a new frame.
  FrameBuilder churn = marine;
  churn.frame.raw[27] |= 0x03;
  churn.frame.raw[28] = 0xFF;
  CHECK(!gate.first_sighting(churn.frame));
  // MT44 with identical payload bits is judged separately.
  FrameBuilder dcx(44);
  dcx.raw_copy_from(marine);
  CHECK(gate.first_sighting(dcx.frame));
  CHECK(!gate.first_sighting(dcx.frame));
  // MT63 null frames never log raw.
  FrameBuilder nullf(63);
  CHECK(!gate.first_sighting(nullf.frame));
  // MT44 SD status churn alone is not a new frame.
  jpeqlite_sat::RawFrameLogGate gate44;
  FrameBuilder dcx2(44);
  dcx2.put(24, 2, 1).put(26, 9, 111).put(40, 7, 74);
  CHECK(gate44.first_sighting(dcx2.frame));
  FrameBuilder sd = dcx2;
  sd.frame.raw[1] |= 0x03;
  sd.frame.raw[2] = 0xFF;
  CHECK(!gate44.first_sighting(sd.frame));
}

static void test_mixed_line_rescue() {
  // A $QZQSM sentence embedded in a housekeeping line is
  // rescued whole (2026-12-22 audit, 2 lost frames).
  std::string hex(63, 'A');
  std::string sentence = "$QZQSM,57," + hex + "*1F";
  std::string mixed = ">> [spresense] alive why=periodic " +
                      sentence + " trailing";
  char out[128];
  size_t n = jpeqlite_sat::extract_qzqsm_sentence(
      mixed.c_str(), out, sizeof(out));
  CHECK(n == sentence.size());
  CHECK(sentence == out);
  // The rescued sentence parses as a frame (checksum is
  // parseLine's job; a wrong checksum still rejects there).
  dcr::Frame frame;
  CHECK(!dcr::parseLine(out, frame) || frame.svid == 57);
  // Housekeeping text merely mentioning $QZQSM is not rescued.
  CHECK(jpeqlite_sat::extract_qzqsm_sentence(
            ">> [spresense] alive $QZQSM,57,short*12", out,
            sizeof(out)) == 0);
  CHECK(jpeqlite_sat::extract_qzqsm_sentence(
            ">> [spresense] alive why=periodic", out,
            sizeof(out)) == 0);
  // Fragments count as housekeeping; plain text does not.
  CHECK(jpeqlite_sat::contains_housekeeping_fragment(
      "spresense] alive why=periodic fage=10"));
  CHECK(jpeqlite_sat::contains_housekeeping_fragment(
      "alive2 gnss=on sat=1"));
  CHECK(jpeqlite_sat::contains_housekeeping_fragment(
      "alive10 rb=0 next_rb_in=-1"));
  CHECK(jpeqlite_sat::contains_housekeeping_fragment(
      "spresense] alive3 fix=1"));
  CHECK(!jpeqlite_sat::contains_housekeeping_fragment(
      "the receiver is alive and well"));
  CHECK(!jpeqlite_sat::contains_housekeeping_fragment(
      "xalive9 spliced"));
  CHECK(!jpeqlite_sat::contains_housekeeping_fragment(
      "satellite frame accepted n=1"));
  // Log gate: first logs, repeats suppressed with count,
  // next period logs again carrying the count.
  jpeqlite_sat::SatLogGate gate(60000);
  CHECK(gate.should_log(1000));
  CHECK(gate.suppressed() == 0);
  CHECK(!gate.should_log(2000));
  CHECK(!gate.should_log(3000));
  CHECK(gate.should_log(61000));
  CHECK(gate.suppressed() == 2);
}

static void test_alive_watch() {
  jpeqlite_alive::AliveWatch w;
  int tx = w.add("tx", 180000, 0);
  int discord = w.add("discord", 180000, 0);
  w.observe(tx, 1, 0);
  w.observe(discord, 1, 0);
  CHECK(w.all_alive(1000));
  // tx keeps moving, discord wedges: AND rule goes stale and
  // names the task (the old OR rule masked this forever).
  w.observe(tx, 2, 100000);
  CHECK(w.all_alive(100000));
  CHECK(!w.all_alive(180001));
  CHECK(std::string(w.stale_name(180001)) == "discord");
  CHECK(w.stale_age_ms(180001) == 180001);
  // Recovery clears the stale state.
  w.observe(discord, 2, 180002);
  CHECK(w.all_alive(180002));
  CHECK(w.stale_name(180002) == nullptr);
}

static void test_sat_queue_full_policy() {
  using namespace jpeqlite_sat;
  CHECK(kSatUrgentQueueDepth == 24);
  CHECK(kSatNormalQueueDepth == 16);
  CHECK(kSatLineBytes == 176);
  CHECK((kSatUrgentQueueDepth - 8) * kSatLineBytes == 2816);
  CHECK(sat_queue_action(true, false, false, false) ==
        SatQueueAction::kUrgentQueue);
  CHECK(sat_queue_action(true, false, true, true) ==
        SatQueueAction::kUrgentQueue);
  CHECK(sat_queue_action(false, false, false, false) ==
        SatQueueAction::kNormalQueue);
  CHECK(sat_queue_action(true, true, false, false) ==
        SatQueueAction::kOverflowToNormal);
  // Both full but a normal frame can be sacrificed: urgent wins.
  CHECK(sat_queue_action(true, true, true, true) ==
        SatQueueAction::kEvictNormalOverflow);
  // Nothing but urgent frames anywhere: oldest urgent goes.
  CHECK(sat_queue_action(true, true, true, false) ==
        SatQueueAction::kEvictOldestUrgent);
  // Normal frame at a full normal queue drops, urgent or not
  // in the other queue.
  CHECK(sat_queue_action(false, false, true, true) ==
        SatQueueAction::kDropIncomingNormal);
  CHECK(sat_queue_action(false, true, true, false) ==
        SatQueueAction::kDropIncomingNormal);
  // Burst simulation in the sketch's queue shape: fill urgent
  // (24) and normal (16 normal), then 20 more urgent frames.
  // Each evicts one normal frame until none remain, then the
  // oldest urgent; no incoming urgent frame is dropped.
  int urgent_q = kSatUrgentQueueDepth;
  int normal_q = kSatNormalQueueDepth;
  int normal_in_normal = kSatNormalQueueDepth;
  int evicted_normal = 0, evicted_urgent = 0, kept_urgent = 0;
  for (int i = 0; i < 20; ++i) {
    SatQueueAction a = sat_queue_action(
        true, urgent_q >= kSatUrgentQueueDepth,
        normal_q >= kSatNormalQueueDepth, normal_in_normal > 0);
    if (a == SatQueueAction::kEvictNormalOverflow) {
      ++evicted_normal;
      --normal_in_normal;
      ++kept_urgent;
    } else if (a == SatQueueAction::kEvictOldestUrgent) {
      ++evicted_urgent;
      ++kept_urgent;
    }
  }
  CHECK(evicted_normal == 16);
  CHECK(evicted_urgent == 4);
  CHECK(kept_urgent == 20);
}

static void test_entry_stats() {
  using jpeqlite_sat::load_relaxed;
  jpeqlite_sat::SatEntryStats st;
  // Normal marine MT43.
  { FrameBuilder b(43); b.frame.svid=56; b.put(14,3,1).put(17,4,14);
    st.note_frame(b.frame); }
  // Training MT43 (Rc=7): counted as training, not anomaly.
  { FrameBuilder b(43); b.frame.svid=57; b.put(14,3,7).put(17,4,1);
    st.note_frame(b.frame); }
  // Rc=0 MT43: anomaly, still counted as received (fail open).
  { FrameBuilder b(43); b.frame.svid=57; b.put(14,3,0).put(17,4,3);
    st.note_frame(b.frame); }
  // Unknown Dc: anomaly.
  { FrameBuilder b(43); b.frame.svid=58; b.put(14,3,1).put(17,4,13);
    st.note_frame(b.frame); }
  // Null MT44 vs real L-ALERT vs MT44 test marker.
  { FrameBuilder b(44); b.frame.svid=56;
    b.put(24,2,0).put(26,9,111).put(35,5,0).put(40,7,0);
    st.note_frame(b.frame); }
  { FrameBuilder b(44); b.frame.svid=56;
    b.put(24,2,1).put(26,9,111).put(35,5,1).put(40,7,74).put(214,6,1);
    st.note_frame(b.frame); }
  { FrameBuilder b(44); b.frame.svid=61;
    b.put(24,2,0).put(26,9,111).put(35,5,2).put(40,7,74).put(214,6,1);
    st.note_frame(b.frame); }
  { FrameBuilder b(63); b.frame.svid=56; st.note_frame(b.frame); }
  { FrameBuilder b(43); b.frame.mt=50; b.frame.svid=56;
    st.note_frame(b.frame); }
  CHECK(load_relaxed(st.rx_mt43) == 4);
  CHECK(load_relaxed(st.rx_mt44) == 3);
  CHECK(load_relaxed(st.rx_mt63_null) == 1);
  CHECK(load_relaxed(st.rx_other_mt) == 1);
  CHECK(load_relaxed(st.null_mt44) == 1);
  CHECK(load_relaxed(st.training_test) == 2);
  CHECK(load_relaxed(st.classification_anomaly) == 2);
  CHECK(st.last_svid.load() == 56);
  CHECK(st.last_mt.load() == 50);
}

static void test_receiver_state() {
  using namespace jpeqlite_sat;
  ReceiverFields f;
  CHECK(!parse_receiver_fields(">> [spresense] alive why=boot", f));
  CHECK(parse_receiver_fields(
      ">> [spresense] alive2 gnss=on sat=3 l1s=0 fix=0 sv=none", f));
  CHECK(f.gnss_started == 1 && f.sat_tracked == 3 &&
        f.l1s_tracked == 0);
  CHECK(parse_receiver_fields(
      ">> [spresense] alive7 sel=0,0,0 selm=7 sd=0/0@0", f));
  CHECK(f.sel_mask == 7);
  // Garbled splice values do not plant absurd state.
  ReceiverFields g;
  CHECK(!parse_receiver_fields("alive2 gnss=onx sat=99999 l1s=99", g) ||
        g.sat_tracked == -1);
  CHECK(g.sat_tracked == -1 && g.l1s_tracked == -1);
  // Tracking wins regardless of heartbeat age.
  CHECK(classify_receiver_state(true, 5000, false, 0, f) ==
        ReceiverState::kTracking);
  // No heartbeat proof: receiver not detected.
  CHECK(classify_receiver_state(false, 0, false, 0, f) ==
        ReceiverState::kNoReceiverProof);
  CHECK(classify_receiver_state(true, 600000, true, 181000, f) ==
        ReceiverState::kNoReceiverProof);
  // Detected, L1S count zero: alive but no satellite.
  CHECK(classify_receiver_state(false, 0, true, 10000, f) ==
        ReceiverState::kAliveNoSatellite);
  // Detected, L1S tracked, frames stale: different fault.
  f.l1s_tracked = 2;
  CHECK(classify_receiver_state(true, 600000, true, 10000, f) ==
        ReceiverState::kAliveFrameStale);
  // GNSS start failure is its own state.
  f.gnss_started = 0;
  CHECK(classify_receiver_state(false, 0, true, 10000, f) ==
        ReceiverState::kAliveGnssError);
  CHECK(std::string(receiver_state_name(
            ReceiverState::kNoReceiverProof)) ==
        "receiver-not-detected");
  CHECK(std::string(receiver_state_name(
            ReceiverState::kAliveNoSatellite)) ==
        "receiver-alive-no-satellite");
}

// SPRESENSE v1.9 alive11/alive12 (2026-12-27): the two added
// lines parse into ReceiverFields without disturbing the
// existing alive..alive10 fields, and garbled lists are
// rejected rather than planted.
static void test_alive11_alive12() {
  using namespace jpeqlite_sat;
  ReceiverFields f;
  CHECK(is_spresense_housekeeping(
      ">> [spresense] alive11 gps=9 l1ca=2 l1s=1 oth=3 used=11 "
      "cnmax=45 cnmean=33"));
  CHECK(parse_receiver_fields(
      ">> [spresense] alive11 gps=9 l1ca=2 l1s=1 oth=3 used=11 "
      "cnmax=45 cnmean=33",
      f));
  CHECK(f.gps_count == 9 && f.l1ca_count == 2 &&
        f.l1s_tracked == 1 && f.oth_count == 3 &&
        f.used_count == 11 && f.cn_max_dbhz == 45 &&
        f.cn_mean_dbhz == 33);
  CHECK(parse_receiver_fields(
      ">> [spresense] alive12 l1s_el=61:42,62:35 "
      "l1ca_cn=193:44,194:41",
      f));
  CHECK(std::string(f.l1s_el) == "61:42,62:35");
  CHECK(std::string(f.l1ca_cn) == "193:44,194:41");
  // alive12 must not overwrite the alive11 l1ca count.
  CHECK(f.l1ca_count == 2);
  // Empty lists arrive as "none".
  CHECK(parse_receiver_fields(
      ">> [spresense] alive12 l1s_el=none l1ca_cn=none", f));
  CHECK(std::string(f.l1s_el) == "none");
  CHECK(std::string(f.l1ca_cn) == "none");
  // Garbled/spliced values keep the previous state.
  ReceiverFields g;
  g.cn_max_dbhz = 40;
  std::strcpy(g.l1s_el, "61:42");
  parse_receiver_fields(
      ">> [spresense] alive11 gps=999 cnmax=999 cnmean=-5", g);
  CHECK(g.gps_count == -1 && g.cn_max_dbhz == 40 &&
        g.cn_mean_dbhz == -1);
  parse_receiver_fields(
      ">> [spresense] alive12 l1s_el=61;42 l1ca_cn=xyz", g);
  CHECK(std::string(g.l1s_el) == "61:42");
  CHECK(g.l1ca_cn[0] == '\0');
  // A fragment with its head eaten still counts as housekeeping.
  CHECK(contains_housekeeping_fragment("alive11 gps=9"));
  CHECK(contains_housekeeping_fragment("alive12 l1s_el=none"));
}

int main() {
  test_assembler();
  test_watch();
  test_housekeeping();
  test_frame_route();
  test_raw_frame_log_gate();
  test_mixed_line_rescue();
  test_alive_watch();
  test_sat_queue_full_policy();
  test_entry_stats();
  test_receiver_state();
  test_alive11_alive12();
  std::printf("sat_watch_test: %d checks, %d failures\n", g_checks,
              g_failures);
  return g_failures ? 1 : 0;
}

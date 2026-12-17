// sat_watch_test.cpp -- host tests for src/sat_link_watch.hpp:
// garbage-tolerant line assembly and satellite-silence supervision
// (2026-12-17: zero satellite frames 10:18-10:23 with no log line
// about it; a NUL garbage byte produced a "len=0" rejected line).
// Build/run:
//   g++ -std=c++17 -Wall -Wextra -fsanitize=address,undefined
//     sat_watch_test.cpp -o /tmp/sat_watch_test && /tmp/sat_watch_test
#include <cstdio>
#include <cstring>
#include <string>

#include "JPEQLITE/src/sat_link_watch.hpp"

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

int main() {
  test_assembler();
  test_watch();
  test_housekeeping();
  std::printf("sat_watch_test: %d checks, %d failures\n", g_checks,
              g_failures);
  return g_failures ? 1 : 0;
}

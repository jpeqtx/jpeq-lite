// ops_health_test.cpp -- host tests for src/ops_health.hpp
// (0.2.20, 2026-12-27): copy-path health judgement for the
// scheduled test message, non-emergency TLS admission, tornado
// stage records across a restart, the marine delayed suffix,
// cycle-stat lines, and the new state_store sections
// (tornado stages / held messages / copy queues / stale task).
// Build/run: run_ops_health_test.sh (g++ -std=c++17, ASan/UBSan).
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include "JPEQLITE/src/ops_health.hpp"
#include "JPEQLITE/src/state/state_store.hpp"

using namespace jpeqlite_ops;
namespace ss = jpeq_lite::state_store;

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

static constexpr uint32_t kHour = 3600000u;

static void test_copy_health() {
  // Quiet period: no attempts at all in the window is ACTIVE
  // (nothing to send is not a broken copy path), as long as the
  // path is configured (and, for MQTT, connected).
  {
    CopyHealth h;
    CHECK(h.active(true, true, true, 10 * kHour));
    CHECK(!h.active(true, false, true, 10 * kHour));  // unconfigured
    CHECK(!h.active(true, true, false, 10 * kHour));    // MQTT down
  }
  // One failure right after a success: still ACTIVE.
  {
    CopyHealth h;
    h.note_outcome(CopyOutcome::kSuccess, true, 1000);
    h.note_outcome(CopyOutcome::kFailure, false, 2000);
    CHECK(h.active(true, true, true, 3000));
  }
  // Three consecutive failures: INACTIVE; a success recovers.
  {
    CopyHealth h;
    h.note_outcome(CopyOutcome::kSuccess, false, 1000);
    h.note_outcome(CopyOutcome::kFailure, false, 2000);
    h.note_outcome(CopyOutcome::kDrop, false, 3000);
    CHECK(h.active(true, true, true, 3500));
    h.note_outcome(CopyOutcome::kFailure, false, 4000);
    CHECK(!h.active(true, true, true, 4500));
    h.note_outcome(CopyOutcome::kSuccess, false, 5000);
    CHECK(h.active(true, true, true, 5500));
  }
  // An emergency-copy failure is decisive until a success.
  {
    CopyHealth h;
    h.note_outcome(CopyOutcome::kSuccess, false, 1000);
    h.note_outcome(CopyOutcome::kFailure, true, 2000);
    CHECK(!h.active(true, true, true, 2500));
    CHECK(h.emergency_unrecovered());
    h.note_outcome(CopyOutcome::kSuccess, false, 3000);
    CHECK(h.active(true, true, true, 3500));
    CHECK(!h.emergency_unrecovered());
  }
  // Last success older than the 3 h test interval and the last
  // attempt failed: INACTIVE.  Same age but last attempt
  // succeeded: ACTIVE (quiet since).
  {
    CopyHealth h;
    h.note_outcome(CopyOutcome::kSuccess, false, 1000);
    h.note_outcome(CopyOutcome::kFailure, false, 1000 + 4 * kHour);
    CHECK(!h.active(true, true, true, 1000 + 4 * kHour + 1000));
    CopyHealth q;
    q.note_outcome(CopyOutcome::kSuccess, false, 1000);
    CHECK(q.active(true, true, true, 1000 + 10 * kHour));
  }
  // Never succeeded and failing for over 30 min: INACTIVE.
  {
    CopyHealth h;
    h.note_outcome(CopyOutcome::kFailure, false, 1000);
    CHECK(h.active(true, true, true, 1000 + 10 * 60000));
    CHECK(!h.active(true, true, true, 1000 + 31 * 60000));
  }
  // Queue backlog older than 30 min with no success since:
  // INACTIVE; a success after the backlog formed clears it.
  {
    CopyHealth h;
    h.note_outcome(CopyOutcome::kSuccess, false, 1000);
    h.note_queued(2000, false);
    CHECK(h.active(true, true, true, 2000 + 10 * 60000));
    CHECK(!h.active(true, true, true, 2000 + 31 * 60000));
    h.note_outcome(CopyOutcome::kSuccess, false, 2000 + 32 * 60000);
    CHECK(h.active(true, true, true, 2000 + 33 * 60000));
    h.note_dequeued();
    CHECK(h.pending() == 0);
  }
  // Window counts.
  {
    CopyHealth h;
    h.note_outcome(CopyOutcome::kSuccess, true, 1000);
    h.note_outcome(CopyOutcome::kFailure, false, 2000);
    h.note_outcome(CopyOutcome::kDrop, true, 3000);
    auto c = h.counts_since(3000, 1500);
    CHECK(c.success == 0 && c.failure == 1 && c.drop == 1);
    CHECK(c.emergency_failure == 0 && c.emergency_drop == 1);
  }
}

static void test_tls_decision() {
  TlsInputs in;
  // Emergency copy never waits, whatever else is happening.
  in.urgent = true;
  in.fetch_session_open = true;
  in.heap_tight = true;
  in.discord_active = true;
  in.discord_queue_depth = 2;
  in.eew_active = true;
  CHECK(tls_decision(TlsJob::kDiscord, in) ==
        TlsDecision::kProceed);
  CHECK(tls_decision(TlsJob::kMail, in) == TlsDecision::kProceed);
  // Discord closes the fetch session, then posts.
  in = TlsInputs{};
  in.fetch_session_open = true;
  CHECK(tls_decision(TlsJob::kDiscord, in) ==
        TlsDecision::kProceedCloseFetchFirst);
  in.fetch_session_open = false;
  CHECK(tls_decision(TlsJob::kDiscord, in) ==
        TlsDecision::kProceed);
  // Mail defers to the next cycle under heap pressure.
  in = TlsInputs{};
  CHECK(tls_decision(TlsJob::kMail, in) == TlsDecision::kProceed);
  in.heap_tight = true;
  CHECK(tls_decision(TlsJob::kMail, in) ==
        TlsDecision::kDeferNextCycle);
  // OTA check defers while Discord is backlogged/posting, heap
  // is tight, or EEW is active.
  in = TlsInputs{};
  CHECK(tls_decision(TlsJob::kOtaCheck, in) ==
        TlsDecision::kProceed);
  in.discord_queue_depth = 1;
  CHECK(tls_decision(TlsJob::kOtaCheck, in) ==
        TlsDecision::kDeferNextCycle);
  in = TlsInputs{};
  in.eew_active = true;
  CHECK(tls_decision(TlsJob::kOtaCheck, in) ==
        TlsDecision::kDeferNextCycle);
  // Fetch waits while a Discord post is in flight.
  in = TlsInputs{};
  in.discord_active = true;
  CHECK(tls_decision(TlsJob::kFetch, in) ==
        TlsDecision::kWaitForDiscord);
  in.discord_active = false;
  CHECK(tls_decision(TlsJob::kFetch, in) ==
        TlsDecision::kProceed);
  // Detail retry: once, and never against EEW/Discord/heap.
  CHECK(detail_retry_allowed(false, false, false, 0));
  CHECK(!detail_retry_allowed(false, false, false, 1));
  CHECK(!detail_retry_allowed(true, false, false, 0));
  CHECK(!detail_retry_allowed(false, true, false, 0));
  CHECK(!detail_retry_allowed(false, false, true, 0));
}

static void test_tornado_stages() {
  TornadoStages t;
  // 50 sent, then 51 must still go out; after 51, a late 50
  // for the same office/validity is suppressed.
  CHECK(t.should_send("office|2026-12-27T10:00", 50));
  t.record("office|2026-12-27T10:00", 50);
  CHECK(t.should_send("office|2026-12-27T10:00", 51));
  CHECK(!t.should_send("office|2026-12-27T10:00", 50));
  t.record("office|2026-12-27T10:00", 51);
  CHECK(!t.should_send("office|2026-12-27T10:00", 50));
  CHECK(!t.should_send("office|2026-12-27T10:00", 51));
  // A different validity is independent.
  CHECK(t.should_send("office|2026-12-27T11:00", 50));
  // An unsent 51 is never suppressed by a sent 50, and an
  // unsent stage is not recorded (a failed enqueue retries).
  TornadoStages u;
  u.record("k", 50);
  CHECK(u.should_send("k", 51));
  // Restart: entries survive through restore with the same
  // judgement (no duplicate 50 after 51, no lost 51).
  TornadoStages r;
  r.restore(t.entries());
  CHECK(!r.should_send("office|2026-12-27T10:00", 50));
  CHECK(!r.should_send("office|2026-12-27T10:00", 51));
  TornadoStages r2;
  TornadoStages only50;
  only50.record("k", 50);
  r2.restore(only50.entries());
  CHECK(r2.should_send("k", 51));
  CHECK(!r2.should_send("k", 50));
}

static void test_marine_delayed() {
  // 2026/12/20 14:35 JST announcement.
  const std::string title =
      "[[MARINE WARNING]] 2026/12/20 14:35 [DCR]";
  // Epoch of 2026-12-20 14:35 JST = 05:35 UTC.
  // days_from_civil check via the suffix behaviour itself:
  // received 16:23 JST is 108 min later -> delayed suffix.
  const int64_t announced =
      1797744900;  // 2026-12-20T05:35:00Z
  CHECK(marine_delayed_suffix(title, announced + 29 * 60)
            .empty());
  CHECK(marine_delayed_suffix(title, announced + 30 * 60) ==
        " <DELAYED 15:05>");
  CHECK(marine_delayed_suffix(
            title, announced + (1 * 60 + 48) * 60) ==
        " <DELAYED 16:23>");
  // Unreadable title time: no suffix, and the caller still
  // sends the warning unchanged.
  CHECK(marine_delayed_suffix("[[MARINE WARNING]] [DCR]",
                              announced + 7200)
            .empty());
  // Clock before the announcement: no suffix.
  CHECK(marine_delayed_suffix(title, announced - 3600).empty());
  CHECK(marine_delayed_suffix(title, 0).empty());
}

static void test_cycle_stats() {
  CycleStats c;
  c.list = 12;
  c.target = 3;
  c.detail_fail = 1;
  c.stale = 2;
  c.expired = 1;
  c.training = 1;
  c.duplicate = 4;
  c.sent = 2;
  char buf[256];
  c.format(buf, sizeof(buf), "tornado");
  CHECK(std::string(buf) ==
        "[tornado] cycle list=12 list_fail=0 target=3 "
        "detail_fail=1 detail_retry=0 stale=2 expired=1 "
        "training=1 duplicate=4 sent=2");
}

static void test_state_sections() {
  ss::PersistedState st;
  st.saved_epoch = 1765620000;
  st.tornado_stages = {{"office|2026-12-27T10:00", 51},
                       {"office2|2026-12-27T11:00", 50}};
  ss::HeldMessagePersist held;
  held.dc = 1;
  held.source_tag = "DCR";
  held.subject_key = "subj\tkey\nwith escapes %";
  held.content_key = "content-key";
  held.lines = {{3, "[[MARINE WARNING]] line"},
                {5, "second\tline"}};
  held.facets = {{"subj", "name", "value"}};
  st.held_messages = {held};
  st.discord_copies = {{true, "urgent copy\ntext"},
                       {false, "normal copy"}};
  ss::MqttCopyPersist mq;
  mq.priority = 2;
  mq.topic = "mesh/topic";
  mq.data = {0x08, 0x01, 0x12, 0x03, 'a', 'b', 'c'};
  st.mqtt_copies = {mq};
  st.wdt_stale_task = "net";
  st.wdt_stale_age_sec = 123;
  st.wdt_stale_epoch = 1765620100;
  auto ser = ss::serialize(st);
  CHECK(ser.ok);
  auto de = ss::deserialize(ser.text);
  CHECK(de.ok);
  ss::PersistedState back = de.state;
  CHECK(back.tornado_stages.size() == 2);
  CHECK(back.tornado_stages[0].key ==
            "office|2026-12-27T10:00" &&
        back.tornado_stages[0].stage == 51);
  CHECK(back.held_messages.size() == 1);
  CHECK(back.held_messages[0].dc == 1);
  CHECK(back.held_messages[0].subject_key ==
        "subj\tkey\nwith escapes %");
  CHECK(back.held_messages[0].lines.size() == 2);
  CHECK(back.held_messages[0].lines[1].priority == 5);
  CHECK(back.held_messages[0].lines[1].text == "second\tline");
  CHECK(back.held_messages[0].facets.size() == 1);
  CHECK(back.held_messages[0].facets[0].value == "value");
  CHECK(back.discord_copies.size() == 2);
  CHECK(back.discord_copies[0].urgent);
  CHECK(back.discord_copies[0].text == "urgent copy\ntext");
  CHECK(back.mqtt_copies.size() == 1);
  CHECK(back.mqtt_copies[0].priority == 2);
  CHECK(back.mqtt_copies[0].topic == "mesh/topic");
  CHECK(back.mqtt_copies[0].data == mq.data);
  CHECK(back.wdt_stale_task == "net");
  CHECK(back.wdt_stale_age_sec == 123);
  CHECK(back.wdt_stale_epoch == 1765620100);
  // Tornado judgement after a restart through the persisted
  // sections: 51 already sent suppresses a late 50; the
  // office with only 50 sent still sends its 51.
  TornadoStages t;
  std::vector<std::pair<std::string, int>> stages;
  for (const auto& e : back.tornado_stages)
    stages.push_back({e.key, e.stage});
  t.restore(stages);
  CHECK(!t.should_send("office|2026-12-27T10:00", 50));
  CHECK(t.should_send("office2|2026-12-27T11:00", 51));

  // An old-format file (no new sections) still parses.
  ss::PersistedState old;
  old.saved_epoch = 1765620000;
  auto old_ser = ss::serialize(old);
  CHECK(old_ser.ok);
  auto old_de = ss::deserialize(old_ser.text);
  CHECK(old_de.ok);
  ss::PersistedState old_back = old_de.state;
  CHECK(old_back.tornado_stages.empty());
  CHECK(old_back.held_messages.empty());
  CHECK(old_back.discord_copies.empty());
  CHECK(old_back.mqtt_copies.empty());
  CHECK(old_back.wdt_stale_task.empty());

  // Bounds are refused, not truncated.
  ss::PersistedState over;
  over.discord_copies.assign(3, {false, "x"});
  CHECK(!ss::serialize(over).ok);
  over = ss::PersistedState{};
  over.mqtt_copies.assign(9, mq);
  CHECK(!ss::serialize(over).ok);
  over = ss::PersistedState{};
  over.held_messages.assign(33, held);
  CHECK(!ss::serialize(over).ok);
}

int main() {
  test_copy_health();
  test_tls_decision();
  test_tornado_stages();
  test_marine_delayed();
  test_cycle_stats();
  test_state_sections();
  std::printf("ops_health_test: %d checks, %d failures\n",
              g_checks, g_failures);
  return g_failures ? 1 : 0;
}

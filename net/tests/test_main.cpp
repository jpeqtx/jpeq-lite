// Host tests for JPEQ Lite Stage C input modules.
// Fixtures are synthetic, derived from the field names/formats read by
// jpeq_tx_yakitama_40.py (no captured production payloads).
#include <cstdio>
#include <string>

#include "jpeq_lite/eew.h"
#include "jpeq_lite/health.h"
#include "jpeq_lite/send_queue.h"
#include "jpeq_lite/weather_state.h"

using namespace jpeq_lite;

static int g_checks = 0;
static int g_failures = 0;
#define CHECK(cond)                                                     \
  do {                                                                  \
    ++g_checks;                                                         \
    if (!(cond)) {                                                      \
      ++g_failures;                                                     \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);       \
    }                                                                   \
  } while (0)

// ---- EEW parsing -----------------------------------------------------------
// Real P2PQuake EEW wire format: code 556, issue.eventId/serial, cancelled.
static const char* kP2pEew = R"JSON({
  "id": "6b1f0000a7689900072acc00", "code": 556, "test": false,
  "cancelled": false,
  "earthquake": {"originTime": "2026/12/14 10:22:15",
    "hypocenter": {"name": "テスト震源", "magnitude": 6.1,
    "latitude": 35.6, "longitude": 140.1, "depth": 40}},
  "issue": {"time": "2026/12/14 10:22:20", "eventId": "20261214102215",
            "serial": "1"},
  "areas": [{"pref": "千葉", "name": "千葉県", "scaleFrom": 40, "scaleTo": 50},
            {"pref": "東京", "name": "東京都", "scaleFrom": 30, "scaleTo": 40}]
})JSON";

static void testP2pParse() {
  auto ev = parseP2pQuakeEew(kP2pEew);
  CHECK(ev.has_value());
  CHECK(ev->code == 562);
  CHECK(ev->eventId == "20261214102215");
  CHECK(ev->originTimeDisplay == "2026/12/14 10:22");
  CHECK(ev->serial && *ev->serial == 1);
  CHECK(!ev->isCancel);
  CHECK(ev->magnitude && *ev->magnitude > 6.0 && *ev->magnitude < 6.2);
  CHECK(ev->depthKm && *ev->depthKm == 40);
  CHECK(ev->latitude && *ev->latitude > 35.5);
  CHECK(ev->areas.size() == 2);
  CHECK(ev->maxScale == 50);
  CHECK(std::string(scaleToLabel(ev->maxScale)) == "5+");

  // Non-EEW codes are not EEW events (551 EQ / 552 tsunami dispatched else).
  CHECK(!parseP2pQuakeEew(R"({"code":551,"_id":"x"})").has_value());
  CHECK(!parseP2pQuakeEew(R"({"code":552,"_id":"x"})").has_value());
  // 561 Userquake / 562 evaluation are NOT EEW (the fatal pre-fix bug:
  // these were accepted and real 556 EEW was dropped).
  CHECK(!parseP2pQuakeEew(R"({"code":561,"_id":"x"})").has_value());
  CHECK(!parseP2pQuakeEew(R"({"code":562,"_id":"x"})").has_value());
  CHECK(!parseP2pQuakeEew(R"({"code":556,"test":true})").has_value());
  // Malformed / trailing garbage / oversize rejected whole.
  CHECK(!parseP2pQuakeEew("{not json").has_value());
  CHECK(!parseP2pQuakeEew(std::string(kP2pEew) + "x").has_value());
  CHECK(!parseP2pQuakeEew(std::string(70000, ' ')).has_value());
  // cancel fallback key, unknown magnitude/depth, invalid coords.
  auto c = parseP2pQuakeEew(
      R"({"code":556,"id":123,"cancelled":true,"earthquake":{"hypocenter":)"
      R"({"name":"x","magnitude":"-","depth":0,"latitude":-200,"longitude":140}},"areas":[]})");
  CHECK(c && c->isCancel && c->eventId == "123");
  CHECK(c && !c->magnitude && c->depthVeryShallow);
  CHECK(c && !c->latitude);
  // M > 10 and depth > 500 flags.
  auto big = parseP2pQuakeEew(
      R"({"code":556,"_id":"b","serial":2,"earthquake":{"hypocenter":)"
      R"({"name":"x","magnitude":10.5,"depth":600}},"areas":[{"name":"a","scaleTo":70}]})");
  CHECK(big && big->magnitudeOver10 && big->depthOver500 && big->maxScale == 70);
  // String numeric fields parse like Python float().
  auto s = parseP2pQuakeEew(
      R"({"code":556,"_id":"s","serial":"3","earthquake":{"hypocenter":)"
      R"({"name":"x","magnitude":"5.5","depth":"10"}},"areas":[]})");
  CHECK(s && s->serial && *s->serial == 3 && s->magnitude);
  // Unicode escape in hypocenter name decodes to UTF-8.
  auto u = parseP2pQuakeEew(
      "{\"code\":556,\"_id\":\"u\",\"serial\":1,\"earthquake\":{\"hypocenter\":"
      "{\"name\":\"\\u6771\\u4eac\"}},\"areas\":[]}");
  CHECK(u && u->hypocenterName == "東京");
}

static const char* kWolfxEew = R"JSON({
  "type": "jma_eew", "isWarn": true, "isCancel": false,
  "Hypocenter": "テスト震源", "Magunitude": 5.9, "MaxIntensity": "5-",
  "Latitude": "35.6", "Longitude": "140.1", "Depth": "40",
  "EventID": "202612130001", "Serial": 2,
  "OriginTime": "2026/12/13 05:52:10"
})JSON";

static void testWolfxParse() {
  CHECK(classifyWolfxFrame(R"({"type":"heartbeat"})") == WolfxKind::kHeartbeat);
  CHECK(classifyWolfxFrame(kWolfxEew) == WolfxKind::kEew);
  CHECK(classifyWolfxFrame(R"({"type":"jma_eq"})") == WolfxKind::kOther);  // no such Wolfx type
  CHECK(classifyWolfxFrame("junk") == WolfxKind::kMalformed);
  auto ev = parseWolfxEew(kWolfxEew);
  CHECK(ev && ev->code == 562 && ev->maxScale == 45);
  CHECK(ev && ev->originTimeDisplay == "2026/12/13 05:52");
  CHECK(ev && ev->areas.size() == 1 && ev->areas[0].scaleTo == 45);
  // Unknown intensity -> 0 (unknown), never intensity 1; magnitude -1 unknown.
  auto unk = parseWolfxEew(
      R"({"type":"jma_eew","isWarn":false,"Hypocenter":"x","Magunitude":-1,)"
      R"("MaxIntensity":"?","EventID":"e2","Serial":1})");
  CHECK(unk && unk->code == 561 && unk->maxScale == 0 && !unk->magnitude);
  CHECK(!parseWolfxEew(R"({"type":"heartbeat"})").has_value());
}

static void testEewGate() {
  EewGate gate;
  auto ev = *parseP2pQuakeEew(kP2pEew);
  CHECK(gate.evaluate(ev, 1000) == EewGate::Decision::kSend);
  // Duplicate (eventId, serial) suppressed — cross-source duplicate too.
  CHECK(gate.evaluate(ev, 1001) == EewGate::Decision::kDropDuplicate);
  // Next serial sends.
  ev.serial = 2;
  CHECK(gate.evaluate(ev, 1002) == EewGate::Decision::kSend);
  // Below min scale (30): filtered, but key recorded (Python order).
  EewEvent low = ev;
  low.eventId = "low";
  low.serial = 1;
  low.maxScale = 20;
  CHECK(gate.evaluate(low, 1003) == EewGate::Decision::kDropFiltered);
  low.maxScale = 50;
  CHECK(gate.evaluate(low, 1004) == EewGate::Decision::kDropDuplicate);
  // Boundary: predicted intensity 3 (scale 30) sends.
  EewEvent edge = ev;
  edge.eventId = "edge3";
  edge.serial = 1;
  edge.maxScale = 30;
  CHECK(gate.evaluate(edge, 1004.5) == EewGate::Decision::kSend);
  // Cancel bypasses dedup/filter for an event this unit sent.
  // A cancel for a never-sent event is dropped (empty quote;
  // see EewGate::evaluate) -- the expectation below was stale
  // against that settled behaviour (found 2026-12-22).
  EewEvent cancel = ev;
  cancel.isCancel = true;
  cancel.maxScale = 0;
  CHECK(gate.evaluate(cancel, 1005) == EewGate::Decision::kSendCancel);
  EewEvent unseenCancel;
  unseenCancel.eventId = "never-seen";
  unseenCancel.isCancel = true;
  CHECK(gate.evaluate(unseenCancel, 1006) ==
        EewGate::Decision::kDropDuplicate);
  // Invalid payload dropped.
  EewEvent invalid;
  CHECK(gate.evaluate(invalid, 1007) == EewGate::Decision::kDropInvalid);

  // Throttle: serial >= 4 within 3 s of last send defers, latest wins.
  EewGate g2;
  EewEvent t = ev;
  t.eventId = "thr";
  t.serial = 4;
  CHECK(g2.evaluate(t, 2000) == EewGate::Decision::kSend);
  t.serial = 5;
  CHECK(g2.evaluate(t, 2001) == EewGate::Decision::kDefer);
  t.serial = 6;
  CHECK(g2.evaluate(t, 2002) == EewGate::Decision::kDefer);
  CHECK(!g2.takeDeferred(2002.5).has_value());
  auto deferred = g2.takeDeferred(2003.0);
  CHECK(deferred && deferred->serial && *deferred->serial == 6);
  CHECK(!g2.takeDeferred(2010).has_value());  // consumed once
  // Serial < 4 is never throttled.
  EewEvent early = ev;
  early.eventId = "early";
  early.serial = 1;
  CHECK(g2.evaluate(early, 3000) == EewGate::Decision::kSend);
  early.serial = 2;
  CHECK(g2.evaluate(early, 3000) == EewGate::Decision::kSend);

  // first_cancel mode.
  EewGate::Config cfg;
  cfg.firstCancelOnly = true;
  EewGate g3(cfg);
  EewEvent f = ev;
  f.eventId = "fc";
  f.serial = 2;
  CHECK(g3.evaluate(f, 4000) == EewGate::Decision::kDropNotFirst);
  f.serial = 1;
  CHECK(g3.evaluate(f, 4001) == EewGate::Decision::kSend);
}

// ---- Weather state ---------------------------------------------------------
static AreaObservation obs(uint32_t area, std::vector<int> kinds,
                           int64_t report = 0, bool liftedOk = true) {
  AreaObservation o;
  o.areaCode = area;
  o.kindCodes = std::move(kinds);
  if (report) o.reportEpoch = report;
  o.liftedOk = liftedOk;
  return o;
}

static void testWeatherLevels() {
  CHECK(warningLevelFromCode(33) == 5);
  CHECK(warningLevelFromCode(43) == 4);
  CHECK(warningLevelFromCode(3) == 3);
  CHECK(warningLevelFromCode(10) == 2);
  CHECK(warningLevelFromCode(99) == 1);
  CHECK(isWarningKind(3) && !isWarningKind(10));
}

static void testWeatherDiff() {
  WeatherStateTable w;
  const uint32_t kTokyo = 130010;
  // Advisory only: state recorded, nothing sendable (warning-only send).
  CHECK(w.apply({obs(kTokyo, {10}, 1000)}, 1000));
  CHECK(w.collectSendable(1000).empty());
  // Advisory -> warning: sendable, level 3.
  CHECK(w.apply({obs(kTokyo, {3}, 1060)}, 1060));
  auto changes = w.collectSendable(1060);
  CHECK(changes.size() == 1 && changes[0].maxLevel == 3);
  CHECK(changes[0].warningKinds.size() == 1);
  // Unchanged re-poll: no re-send.
  CHECK(w.apply({obs(kTokyo, {3}, 1120)}, 1120));
  CHECK(w.collectSendable(1120).empty());
  // Upgrade warning(03) -> urgent(43): sendable, upgrade flag, no lifted.
  CHECK(w.apply({obs(kTokyo, {43}, 1180)}, 1180));
  changes = w.collectSendable(1180);
  CHECK(changes.size() == 1 && changes[0].upgrade && changes[0].maxLevel == 4);
  CHECK(w.pendingLiftedCount() == 0);
  // Downgrade urgent(43) -> warning(03): lifted entry with downgrade=true,
  // and the remaining warning is sendable again (snapshot changed).
  CHECK(w.apply({obs(kTokyo, {3}, 1240)}, 1240));
  CHECK(w.pendingLiftedCount() == 1);
  changes = w.collectSendable(1240);
  CHECK(changes.size() == 1 && changes[0].maxLevel == 3);
  // Lifted collection respects the 30 s delay after last warning send.
  CHECK(w.collectLifted(1250, 1240).empty());
  auto lifted = w.collectLifted(1271, 1240);
  CHECK(lifted.size() == 1 && lifted[0].second.size() == 1);
  CHECK(lifted[0].second[0].code == 43 && lifted[0].second[0].downgrade);
  CHECK(lifted[0].second[0].newCode && *lifted[0].second[0].newCode == 3);
  // Warning -> advisory: downgrade to advisory code 10.
  CHECK(w.apply({obs(kTokyo, {10}, 1300)}, 1300));
  CHECK(w.collectSendable(1300).empty());  // no warning kinds left
  lifted = w.collectLifted(1400, 1300);
  CHECK(lifted.size() == 1 && lifted[0].second[0].downgrade);
  CHECK(lifted[0].second[0].newCode && *lifted[0].second[0].newCode == 10);
  // Re-issue after full lift sends again (snapshot was cleared).
  CHECK(w.apply({obs(kTokyo, {3}, 1500)}, 1500));
  CHECK(w.collectSendable(1500).size() == 1);
  // Full lift with nothing remaining: lifted, not downgrade.
  CHECK(w.apply({obs(kTokyo, {}, 1600)}, 1600));
  lifted = w.collectLifted(1700, 1500);
  CHECK(lifted.size() == 1 && !lifted[0].second[0].downgrade);
}

static void testWeatherPartialFailureAndRecovery() {
  WeatherStateTable w;
  const uint32_t a = 130010, b = 140010;
  w.seedWithoutSend({obs(a, {3}, 1000), obs(b, {6}, 1000)}, 1000);
  // Startup seeding: unchanged state is not re-sent.
  CHECK(w.apply({obs(a, {3}, 1060), obs(b, {6}, 1060)}, 1060));
  CHECK(w.collectSendable(1060).empty());
  // Partial failure: area b absent from observations -> state preserved,
  // no lifted judgement for b; area a changes normally.
  CHECK(w.apply({obs(a, {43}, 1120)}, 1120));
  CHECK(w.kindsOf(b).size() == 1 && w.kindsOf(b)[0].code == 6);
  CHECK(w.pendingLiftedCount() == 0);
  CHECK(w.collectSendable(1120).size() == 1);
  // liftedOk=false: kinds replaced but no lifted entry produced.
  CHECK(w.apply({obs(b, {}, 1180, false)}, 1180));
  CHECK(w.kindsOf(b).empty());
  CHECK(w.pendingLiftedCount() == 0);
  // Recovery with unchanged warnings after outage: no re-send.
  WeatherStateTable w2;
  w2.seedWithoutSend({obs(a, {3}, 2000)}, 2000);
  for (int i = 0; i < 5; ++i) { /* outage: no apply calls */ }
  CHECK(w2.apply({obs(a, {3}, 2600)}, 2600));
  CHECK(w2.collectSendable(2600).empty());
  CHECK(w2.pendingLiftedCount() == 0);
  // Reappearing kind cancels pending lifted.
  WeatherStateTable w3;
  w3.apply({obs(a, {3}, 3000)}, 3000);
  w3.collectSendable(3000);
  w3.apply({obs(a, {}, 3060)}, 3060);
  CHECK(w3.pendingLiftedCount() == 1);
  w3.apply({obs(a, {3}, 3120)}, 3120);
  CHECK(w3.pendingLiftedCount() == 0);
  // Partial seeding must not clear another area's sent
  // snapshot: seed b, then seed only a (b missing from a
  // partial first cycle); b unchanged afterwards is no re-send.
  WeatherStateTable w6;
  w6.seedWithoutSend({obs(a, {3}, 5000), obs(b, {6}, 5000)}, 5000);
  w6.seedWithoutSend({obs(a, {3}, 5060)}, 5060);
  CHECK(w6.apply({obs(a, {3}, 5120), obs(b, {6}, 5120)}, 5120));
  CHECK(w6.collectSendable(5120).empty());
  // Bounds: too many kinds rejected, previous state intact.
  WeatherStateTable::Config cfg;
  cfg.maxKindsPerArea = 2;
  WeatherStateTable w4(cfg);
  w4.apply({obs(a, {3}, 4000)}, 4000);
  CHECK(!w4.apply({obs(a, {3, 6, 7}, 4060)}, 4060));
  CHECK(w4.kindsOf(a).size() == 1 && w4.kindsOf(a)[0].code == 3);
  // Stale warning (issued >= 6 h ago) excluded from sendable.
  WeatherStateTable w5;
  w5.apply({obs(a, {3}, 10000)}, 10000);
  CHECK(w5.collectSendable(10000 + 6 * 3600).empty());
}

// ---- Send queue ------------------------------------------------------------
static void testSendQueue() {
  // Rank order (2026-12-17).
  CHECK(normalPriorityForText("[[TSUNAMI WR]] x") == 3);
  CHECK(normalPriorityForText("[EQ] x") == 4);
  CHECK(normalPriorityForText("[WX] x") == 5);
  CHECK(normalPriorityForText("[MW] x") == 5);
  CHECK(normalPriorityForText("[[TYPHOON INFO]] x") == 6);
  CHECK(normalPriorityForText("[[RIVER FLOOD]] x") == 6);
  CHECK(normalPriorityForText("[VOLCANO] x") == 6);
  CHECK(normalPriorityForText("[[MEGAQUAKE INFO]] x") == 4);
  CHECK(normalPriorityForText("[AFTERSHOCK] x") == 4);
  CHECK(normalPriorityForText("[NANKAI TROUGH] x") == 4);
  CHECK(normalPriorityForText("hello") == 7);
  CHECK(normalPriorityForText("[[SCH_TX]] x") == 8);
  CHECK(priority::weatherBody(5) == 5);

  PrioritySendQueue q;
  auto push = [&](int prio, bool interrupt, const char* text) {
    return q.push(SendItem{prio, SendKind::kNormal, interrupt, text, ""},
                  0, 0);
  };
  // Queued in reverse rank order; pop must follow rank, FIFO in rank.
  push(priority::kMemorial, false, "memorial");
  push(priority::kDm, false, "dm");
  push(priority::kNormalTyphoon, false, "typhoon");
  push(priority::kNormalWeather, false, "wx");
  push(priority::kNormalWeather, false, "marine");
  push(priority::kNormalEq, false, "eq");
  push(priority::kTsunami, false, "tsunami");
  push(priority::kEew, true, "[EEW #1] x");
  push(priority::kJalert, true, "<<J-ALERT>> x");
  CHECK(q.pop()->text == "<<J-ALERT>> x");
  CHECK(q.pop()->text == "[EEW #1] x");
  CHECK(q.pop()->text == "tsunami");
  CHECK(q.pop()->text == "eq");
  CHECK(q.pop()->text == "wx");
  CHECK(q.pop()->text == "marine");
  CHECK(q.pop()->text == "typhoon");
  CHECK(q.pop()->text == "dm");
  CHECK(q.pop()->text == "memorial");
  CHECK(!q.pop().has_value());
  // Duplicate suppression window (15 s).
  PrioritySendQueue q2;
  SendItem item{5, SendKind::kNormal, false, "[WX] same", ""};
  CHECK(q2.push(item, 100) == PrioritySendQueue::PushResult::kQueued);
  CHECK(q2.push(item, 110) ==
        PrioritySendQueue::PushResult::kSuppressedDuplicate);
  CHECK(q2.push(item, 116) == PrioritySendQueue::PushResult::kQueued);
  // Overflow drops lowest rank (newest among ties), EEW survives.
  PrioritySendQueue q3(3);
  q3.push(SendItem{7, SendKind::kNormal, false, "a", ""}, 0, 0);
  q3.push(SendItem{7, SendKind::kNormal, false, "b", ""}, 0, 0);
  q3.push(SendItem{7, SendKind::kNormal, false, "c", ""}, 0, 0);
  CHECK(q3.push(SendItem{2, SendKind::kUrgent, true, "[EEW] x", ""},
                0, 0) == PrioritySendQueue::PushResult::kQueued);
  CHECK(q3.size() == 3 && q3.droppedOverflowCount() == 1);
  CHECK(q3.pop()->text == "[EEW] x");
  CHECK(q3.pop()->text == "a");
  // Oversize rejected, not truncated.
  PrioritySendQueue q4(4, 8);
  CHECK(q4.push(SendItem{2, SendKind::kUrgent, true, "123456789", ""},
                0, 0) == PrioritySendQueue::PushResult::kRejectedOversize);
  CHECK(q4.empty());
  // Flood at cap 2200: EEW/J-ALERT always enter; a queue full of
  // interrupt chunks grows past the cap instead of dropping one.
  PrioritySendQueue q5;
  CHECK(q5.capacity() == 2200);
  int queued = 0, dropped = 0;
  for (int i = 0; i < 2600; ++i) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "[[TEST]] flood %d", i);
    auto r = q5.push(SendItem{7, SendKind::kNormal, false, buf, ""}, 0, 0);
    if (r == PrioritySendQueue::PushResult::kQueued) ++queued;
    if (r == PrioritySendQueue::PushResult::kDroppedOverflow) ++dropped;
  }
  CHECK(queued == 2200 && dropped == 400);
  CHECK(q5.size() == 2200 && q5.droppedOverflowCount() == 400);
  CHECK(q5.highWater() == 2200);
  CHECK(q5.push(SendItem{1, SendKind::kJalert, true, "<<J-ALERT>> x", ""},
                0, 0) == PrioritySendQueue::PushResult::kQueued);
  CHECK(q5.push(SendItem{2, SendKind::kUrgent, true, "[EEW] x", ""},
                0, 0) == PrioritySendQueue::PushResult::kQueued);
  CHECK(q5.size() == 2200);
  CHECK(q5.pop()->text == "<<J-ALERT>> x");
  CHECK(q5.pop()->text == "[EEW] x");
  PrioritySendQueue q6(3);
  for (int i = 0; i < 5; ++i) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "[EEW #%d] x", i);
    CHECK(q6.push(SendItem{2, SendKind::kUrgent, true, buf, ""}, 0, 0) ==
          PrioritySendQueue::PushResult::kQueued);
  }
  CHECK(q6.size() == 5 && q6.droppedOverflowCount() == 0);
  CHECK(q6.urgentOverflowCount() == 2);
  q6.clear();
  CHECK(q6.empty());
}

// ---- Health ----------------------------------------------------------------
static void testHealth() {
  SourceHealth h;
  CHECK(h.state() == HealthState::kHealthy);
  CHECK(h.successAgeSec(100) == -1);
  h.recordFailure(100);
  CHECK(h.state() == HealthState::kDegraded);
  h.recordFailure(160);
  CHECK(h.state() == HealthState::kDegraded);
  h.recordFailure(220);
  CHECK(h.state() == HealthState::kDown);
  CHECK(h.consumeOutageEvent());
  CHECK(!h.consumeOutageEvent());  // once per outage
  h.recordFailure(280);
  CHECK(!h.consumeOutageEvent());
  // Hysteresis: one success is not enough to leave Down.
  h.recordSuccess(340);
  CHECK(h.state() == HealthState::kDown);
  CHECK(h.consecutiveFailures() == 0);
  CHECK(h.successAgeSec(400) == 60);
  h.recordSuccess(400);
  CHECK(h.state() == HealthState::kHealthy);
  CHECK(h.consumeRecoveryEvent());
  // Failure during recovery resets the success count.
  SourceHealth h2;
  h2.recordFailure(0); h2.recordFailure(0); h2.recordFailure(0);
  h2.recordSuccess(10);
  h2.recordFailure(20);
  h2.recordSuccess(30);
  CHECK(h2.state() == HealthState::kDown);

  // Failover hold-down: switch on Down, stay for min dwell even if the
  // primary recovers immediately, then switch back.
  SourceHealth primary;
  FailoverSelector sel;  // dwell 120 s
  CHECK(!sel.useFallback(primary, 0));
  primary.recordFailure(0); primary.recordFailure(0); primary.recordFailure(0);
  CHECK(sel.useFallback(primary, 10));
  primary.recordSuccess(20); primary.recordSuccess(30);
  CHECK(primary.state() == HealthState::kHealthy);
  CHECK(sel.useFallback(primary, 60));    // dwell not yet met
  CHECK(!sel.useFallback(primary, 131));  // dwell met + healthy -> back

  Backoff ws(3, 30);
  CHECK(ws.nextDelaySec() == 3);
  CHECK(ws.nextDelaySec() == 6);
  CHECK(ws.nextDelaySec() == 12);
  CHECK(ws.nextDelaySec() == 24);
  CHECK(ws.nextDelaySec() == 30);
  CHECK(ws.nextDelaySec() == 30);
  ws.reset();
  CHECK(ws.nextDelaySec() == 3);
  Backoff jalert(10, 60);
  CHECK(jalert.nextDelaySec() == 10);
  CHECK(jalert.nextDelaySec() == 20);
  CHECK(jalert.nextDelaySec() == 40);
  CHECK(jalert.nextDelaySec() == 60);
}

int main() {
  testP2pParse();
  testWolfxParse();
  testEewGate();
  testWeatherLevels();
  testWeatherDiff();
  testWeatherPartialFailureAndRecovery();
  testSendQueue();
  testHealth();
  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}

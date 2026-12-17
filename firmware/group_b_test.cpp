#include <cstdio>
#include <string>
#include "jpeq_lite/eew.h"
#include "jpeq_lite/net_parse.h"
static int fails = 0;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL %d %s\n", __LINE__, #x); ++fails; } } while (0)
int main() {
  using namespace jpeq_lite;
  // Wolfx MaxIntensity Japanese form + training + warn floor
  auto w = parseWolfxEew(R"({"type":"jma_eew","EventID":"e1","Serial":1,"isWarn":true,"isCancel":false,"Hypocenter":"x","Magunitude":6.0,"Depth":40,"Latitude":35,"Longitude":140,"OriginTime":"2026/12/14 10:00:00","MaxIntensity":"5弱"})");
  CHECK(w && w->maxScale == 45);
  auto w2 = parseWolfxEew(R"({"type":"jma_eew","EventID":"e1","Serial":2,"isWarn":true,"Hypocenter":"x","MaxIntensity":"不明"})");
  CHECK(w2 && w2->maxScale == 45);
  CHECK(!parseWolfxEew(R"({"type":"jma_eew","EventID":"e1","Serial":1,"isTraining":true,"MaxIntensity":"6強"})"));
  auto w3 = parseWolfxEew(R"({"type":"jma_eew","EventID":"e2","Serial":1,"isWarn":false,"Hypocenter":"x","MaxIntensity":"6強"})");
  CHECK(w3 && w3->maxScale == 60);
  // EEW cancel: empty + double dropped, sent once
  EewGate gate;
  EewEvent ev; ev.eventId = "a"; ev.serial = 1; ev.maxScale = 50;
  ev.areas.push_back({"x", 0, 50});
  EewEvent cancel = ev; cancel.isCancel = true; cancel.serial = 2;
  CHECK(gate.evaluate(cancel, 100) == EewGate::Decision::kDropDuplicate);
  CHECK(gate.evaluate(ev, 101) == EewGate::Decision::kSend);
  CHECK(gate.evaluate(cancel, 102) == EewGate::Decision::kSendCancel);
  CHECK(gate.evaluate(cancel, 103) == EewGate::Decision::kDropDuplicate);
  // 551 issue.type/correct, distant
  auto eq = parseP2pQuakeEq(R"({"code":551,"_id":"q1","issue":{"type":"Foreign","correct":"ScaleAndDestination"},"earthquake":{"time":"2026/12/14 10:00:00","maxScale":-1,"domesticTsunami":"Checking","hypocenter":{"name":"x","magnitude":7.0,"depth":10,"latitude":0,"longitude":140}},"points":[]})");
  CHECK(eq && eq->report.issue_type == "Foreign" && eq->report.correction && eq->report.max_scale == -1);
  auto eq2 = parseP2pQuakeEq(R"({"code":551,"_id":"q2","issue":{"type":"ScalePrompt","correct":"None"},"earthquake":{"maxScale":40,"hypocenter":{}},"points":[]})");
  CHECK(eq2 && eq2->report.preliminary && !eq2->report.correction);
  CHECK(!parseP2pQuakeEq(R"({"code":551,"_id":"q3","test":true,"earthquake":{"maxScale":40},"points":[]})"));
  // VTSE41 training + VTSE51 observation
  const char* vtse41 = "<Report><Control><Status>訓練</Status></Control><Head><EventID>t1</EventID><InfoType>発表</InfoType><ReportDateTime>2026-12-14T10:00:00+09:00</ReportDateTime></Head><Body><Tsunami><Forecast><Item><Kind><Name>津波警報</Name></Kind><Areas><Area><Name>area1</Name><Code>100</Code></Area></Areas><Status>発表</Status></Item></Forecast></Tsunami></Body></Report>";
  auto ts = parseVtsegTsunami(vtse41);
  CHECK(ts && ts->is_test && ts->areas.size() == 1);
  const char* vtse51 = "<Report><Control><Status>通常</Status></Control><Head><EventID>t2</EventID></Head><Body><Tsunami><Observation><Item><Area><Name>area1</Name></Area><Station><Name>station1</Name></Station><MaxHeight><TsunamiHeight>0.5m</TsunamiHeight></MaxHeight></Item></Observation></Tsunami></Body></Report>";
  auto obs = parseVtsegObservation(vtse51);
  CHECK(obs && obs->size() == 1 && (*obs)[0].name_jp == "station1" && !(*obs)[0].is_test);
  // volcano sent snapshot survives restore (unsent change kept)
  VolcanoTracker vt;
  ParsedVolcano pv; pv.volcano_name_jp = "v"; pv.level = 2; pv.condition = "発表";
  CHECK(vt.apply(pv, 100).has_value());
  auto snap = vt.snapshots();
  CHECK(snap.size() == 1 && snap[0].sent_valid && snap[0].sent_level == 2);
  VolcanoTracker vt2;
  ParsedVolcano pv3 = pv; pv3.level = 3; pv3.condition = "引上げ";
  vt2.seed(pv3, 200);
  vt2.restoreSent("v", snap[0].sent_valid, snap[0].sent_level, snap[0].sent_condition, snap[0].sent_warning_type);
  CHECK(vt2.apply(pv3, 201).has_value());  // change while down still sent
  std::printf(fails ? "group_b: %d FAIL\n" : "group_b: all pass\n", fails);
  return fails ? 1 : 0;
}

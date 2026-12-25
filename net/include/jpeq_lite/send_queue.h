// Priority send queue mirroring UnifiedSendQueue + priority assignment in
// jpeq_tx_yakitama_40.py (lines 2825-2878, 3440, 4267-4283, 6526-6581).
// Smaller priority number = sent earlier; FIFO within one priority.
// Overflow drops the lowest-priority item (Python scans the heap for the
// maximum priority; ties there are heap-order dependent, here the newest
// among the lowest priority is dropped so older queued warnings survive).
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace jpeq_lite {

enum class SendKind { kJalert, kUrgent, kNormal, kMemorial, kDm };

struct SendItem {
  int priority = 7;
  SendKind kind = SendKind::kNormal;
  // Interrupt (pacing preemption) is allowed for J-ALERT,
  // L-ALERT, EEW and tsunami (tsunami added 2026-12-25 so a
  // tsunami report never waits out a normal tail or a relay).
  // Normal items are ordered by priority rank below (EQ before
  // weather/marine ...), FIFO within one rank; they never
  // preempt pacing.
  bool interrupt = false;
  std::string text;
  std::string target;  // DM destination node id, empty for channel
  // DM PKI key (Python PrioritySendItem.dm_key); empty = plain DM.
  std::optional<std::array<uint8_t, 32>> dm_key{};
  int dm_resends = 0;  // Python dm_resends (ACK resend cap 1)
  // Chunk group (one Python queue item split by split_message):
  // pacing uses the 5 s split gap inside a group and the kind tail
  // after its last chunk, as Python's worker does.
  uint32_t group_id = 0;
  uint16_t chunk_index = 0;
  uint16_t chunk_count = 1;
  // Discord form when it differs from the LoRa chunk text: EEW/EQ
  // combined post (body + map URL / all lines, newline-joined) is
  // carried on the group's first chunk only.  Empty = post `text`.
  std::string discord_text{};
  bool discord_skip = false;       // no Discord copy for this chunk
  bool skip_dedup = false;         // URL-line exemption (LoRa+Discord)
  bool discord_skip_dedup = false; // weather URL line (Discord only)
  // testall serial command (2026-12-14): run id + pattern index
  // identify the chunk so the sketch can log per-pattern results
  // and abort/stop the remaining chunks of a run.  0/-1 = not a
  // testall chunk.  lora_only suppresses the MQTT/Discord copies
  // (LoRa reception test, like pacetest).
  // Per-telegram trace (2026-12-14): one id per offered report,
  // shared by all its lines/chunks, plus the epoch second it was
  // queued (fetch/queue stamp from the pipeline offer).  The
  // sketch logs [tg] fetch/queue lines and stamps the [tx] send
  // line with tg id + queue wait, so fetch->queue->send times can
  // be lined up per telegram against the Python JPEQ log.
  uint32_t tg_id = 0;
  int64_t queued_epoch_sec = 0;
  uint32_t test_run = 0;
  int test_pattern = -1;
  bool lora_only = false;
};

// Priority ranks (2026-12-17, YNGMT; smaller = earlier, FIFO
// within one rank):
//   1 J-ALERT / L-ALERT   (interrupt)
//   2 EEW                 (interrupt)
//   3 tsunami             (interrupt)
//   4 earthquake report
//   5 weather / marine
//   6 typhoon / flood / volcano
//   7 other / DM
//   8 scheduled test / memorial
namespace priority {
inline constexpr int kJalert = 1;
inline constexpr int kEew = 2;
inline constexpr int kUrgent = kEew;  // kind threshold (EEW)
inline constexpr int kTsunami = 3;
inline constexpr int kNormalEq = 4;
inline constexpr int kNormalWeather = 5;
inline constexpr int kMarine = 5;
inline constexpr int kWeatherHeader = 5;
inline constexpr int kNormalTyphoon = 6;
inline constexpr int kFlood = 6;
inline constexpr int kVolcano = 6;
inline constexpr int kNormalOther = 7;
inline constexpr int kDm = 7;
inline constexpr int kScheduled = 8;
inline constexpr int kMemorial = 8;
inline int weatherBody(int /*maxLevel*/) { return kNormalWeather; }
}  // namespace priority

// _get_normal_priority(text) by header prefix (line 6571).
int normalPriorityForText(const std::string& text);

class PrioritySendQueue {
 public:
  // Python MAX_SEND_QUEUE_SIZE = 2200. Lite now uses the same cap:
  // on ESP32S3 the heap vector and chunk texts (>=32 B allocations)
  // live in PSRAM via heap_caps_malloc_extmem_enable(32), so 2200
  // chunks cost PSRAM (~0.35 MiB entries + texts), not internal RAM.
  // Text cap: Python splits to 200-byte chunks at send time
  // (MAX_CHUNK_CHARS); queued texts (e.g. weather lines) can exceed
  // that, so the cap here is 1024 bytes and oversize items are
  // rejected, never truncated silently.
  explicit PrioritySendQueue(std::size_t maxSize = 2200,
                             std::size_t maxTextBytes = 1024)
      : maxSize_(maxSize), maxTextBytes_(maxTextBytes) {
    // One up-front allocation (PSRAM on device) instead of repeated
    // growth while warnings concentrate.
    heap_.reserve(maxSize_);
    recent_.reserve(kRecentCap);
  }

  enum class PushResult { kQueued, kDroppedOverflow, kRejectedOversize,
                          kSuppressedDuplicate };
  // dedupWindowSec > 0 enables Python's recent-duplicate suppression
  // (DUPLICATE_SUPPRESS_SEC = 15, SHA-1 of channel+text, line 6513);
  // here the full text is compared within a bounded recent list.
  PushResult push(SendItem item, double nowEpochSec,
                  double dedupWindowSec = 15.0);
  std::optional<SendItem> pop();
  std::size_t size() const { return heap_.size(); }
  bool empty() const { return heap_.empty(); }
  std::size_t capacity() const { return maxSize_; }
  std::size_t droppedOverflowCount() const { return dropped_; }
  // Times an EEW/J-ALERT chunk was kept beyond the cap because every
  // queued chunk was urgent (urgent chunks are never dropped).
  std::size_t urgentOverflowCount() const { return urgent_overflow_; }
  std::size_t highWater() const { return high_water_; }
  // Approximate queued text bytes (PSRAM cost indicator).
  std::size_t queuedTextBytes() const {
    std::size_t n = 0;
    for (const auto& e : heap_)
      n += e.item.text.size() + e.item.discord_text.size() +
           e.item.target.size();
    return n;
  }
  void clear() { heap_.clear(); }
  // Remove every queued item matching `pred` (testall abort/stop);
  // returns how many were removed.  Heap order is rebuilt; the
  // recent-duplicate list is left alone (testall bypasses it).
  template <typename Pred>
  std::size_t remove_if(Pred pred) {
    std::size_t before = heap_.size();
    heap_.erase(std::remove_if(heap_.begin(), heap_.end(),
                               [&](const Entry& e) {
                                 return pred(e.item);
                               }),
                heap_.end());
    if (heap_.size() != before)
      std::make_heap(heap_.begin(), heap_.end(), lowerPrecedence);
    return before - heap_.size();
  }

 private:
  struct Entry {
    int priority;
    uint64_t seq;
    SendItem item;
  };
  static bool lowerPrecedence(const Entry& a, const Entry& b) {
    // For std::*_heap: "largest" under this ordering pops first.
    // Interrupt (J/L rank 1, EEW rank 2, tsunami rank 3) first,
    // then normal items by rank, FIFO within one rank.
    if (a.item.interrupt != b.item.interrupt)
      return !a.item.interrupt;
    if (a.priority != b.priority) return a.priority > b.priority;
    return a.seq > b.seq;
  }
  std::size_t maxSize_;
  std::size_t maxTextBytes_;
  std::vector<Entry> heap_;
  uint64_t counter_ = 0;
  std::size_t dropped_ = 0;
  std::size_t urgent_overflow_ = 0;
  std::size_t high_water_ = 0;
  struct Recent { std::string text; double at; };
  std::vector<Recent> recent_;
  static constexpr std::size_t kRecentCap = 128;
};

}  // namespace jpeq_lite

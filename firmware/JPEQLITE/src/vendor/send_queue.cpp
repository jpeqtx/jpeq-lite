#include "jpeq_lite/send_queue.h"

#include <algorithm>

namespace jpeq_lite {

int normalPriorityForText(const std::string& text) {
  auto starts = [&](const char* prefix) {
    return text.rfind(prefix, 0) == 0;
  };
  if (starts("[[SCH_TX]]")) return priority::kScheduled;
  // Internal category separation (2026-12-19): text-derived rank
  // must agree with the pipeline category rank for every form, so
  // a tsunami/EEW line can never fall to kNormalOther and be
  // overtaken by weather queued after it.
  if (starts("<<J-ALERT>>") || starts("<<L-ALERT>>") ||
      starts("[[TEST]] <<J-ALERT>>") || starts("[[TEST]] <<L-ALERT>>"))
    return priority::kJalert;
  if (starts("[EEW]") || starts("[EEW #")) return priority::kEew;
  if (starts("[[TSUNAMI") || starts("[TSUNAMI") ||
      starts("[MAJOR TSUNAMI") || starts("[[NW PACIFIC TSUNAMI]]") ||
      starts("[NW PACIFIC TSUNAMI]") ||
      starts("[U/G: MAJOR TSUNAMI") || starts("[D/G: MAJOR TSUNAMI") ||
      starts("[U/G: TSUNAMI") || starts("[D/G: TSUNAMI"))
    return priority::kTsunami;
  if (starts("[[EARTHQUAKE]]") || starts("[EQ]") ||
      starts("[[MEGAQUAKE") || starts("[AFTERSHOCK]") ||
      starts("[NANKAI TROUGH]"))
    // Megaquake body lines share the title's rank (2026-12-19):
    // at kNormalOther the body could be overtaken by weather/
    // typhoon lines queued after the title, splitting the pair.
    return priority::kNormalEq;
  if (starts("[[WEATHER WARNING]]") || starts("[[MARINE") ||
      starts("[[TORNADO") || starts("[WX]") || starts("[MW]"))
    return priority::kNormalWeather;
  if (starts("[[TYPHOON INFO]]") || starts("[TY ") ||
      starts("[TY No.") || starts("[[RIVER FLOOD]]") ||
      starts("[[VOLCANO") || starts("[VOLCANO]"))
    return priority::kNormalTyphoon;  // rank 6: typhoon/flood/volcano
  return priority::kNormalOther;
}

PrioritySendQueue::PushResult PrioritySendQueue::push(SendItem item, double now,
                                                      double dedupWindowSec) {
  if (item.text.size() > maxTextBytes_) return PushResult::kRejectedOversize;
  std::string pending_recent;  // dedup key, recorded once queued
  // Python skip_dedup (URL lines): neither checked nor recorded.
  if (dedupWindowSec > 0 && !item.skip_dedup) {
    recent_.erase(std::remove_if(recent_.begin(), recent_.end(),
                                 [&](const Recent& r) {
                                   return now - r.at > dedupWindowSec;
                                 }),
                  recent_.end());
    // Dedup key includes the DM target: the same reply text to two
    // different requesters must both go out (Python dedups per
    // channel; a DM target is its own channel here).
    std::string dedup_key = item.target + "\x1f" + item.text;
    for (const auto& r : recent_)
      if (r.text == dedup_key) return PushResult::kSuppressedDuplicate;
    // Recorded below, only once the chunk is actually queued:
    // recording here marked an overflow-dropped chunk as sent
    // and suppressed its repeat for the whole window
    // (2026-12-22 audit).
    pending_recent = dedup_key;
  }
  Entry entry{item.priority, counter_++, std::move(item)};
  heap_.push_back(std::move(entry));
  std::push_heap(heap_.begin(), heap_.end(), lowerPrecedence);
  if (heap_.size() > maxSize_) {
    // Drop lowest priority; among ties the newest (largest seq).
    auto victim = std::max_element(
        heap_.begin(), heap_.end(), [](const Entry& a, const Entry& b) {
          if (a.priority != b.priority) return a.priority < b.priority;
          return a.seq < b.seq;
        });
    if (victim->item.interrupt) {
      // Every queued chunk is interrupt class (J/L, EEW,
      // tsunami): interrupt chunks are
      // never dropped, so the queue grows past the cap instead
      // (PSRAM-backed; counted for the log/stat surface). Python
      // would drop one here; this is a deliberate strengthening.
      ++urgent_overflow_;
    } else {
      bool droppedNew = (victim->seq == counter_ - 1);
      heap_.erase(victim);
      std::make_heap(heap_.begin(), heap_.end(), lowerPrecedence);
      ++dropped_;
      if (droppedNew) {
        pending_recent.clear();
        return PushResult::kDroppedOverflow;
      }
    }
  }
  if (!pending_recent.empty()) {
    recent_.push_back({pending_recent, now});
    pending_recent.clear();
    if (recent_.size() > kRecentCap)
      recent_.erase(recent_.begin(),
                    recent_.begin() + (recent_.size() - kRecentCap));
  }
  if (heap_.size() > high_water_) high_water_ = heap_.size();
  return PushResult::kQueued;
}

std::optional<SendItem> PrioritySendQueue::pop() {
  if (heap_.empty()) return std::nullopt;
  std::pop_heap(heap_.begin(), heap_.end(), lowerPrecedence);
  SendItem item = std::move(heap_.back().item);
  heap_.pop_back();
  return item;
}

}  // namespace jpeq_lite

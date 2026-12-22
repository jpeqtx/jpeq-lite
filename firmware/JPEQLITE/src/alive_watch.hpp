// alive_watch.hpp -- per-task liveness for the housekeep
// watchdog feed (2026-12-22 audit).
//
// The previous rule fed the task watchdog while ANY worker
// task's alive counter moved (OR), so one wedged task was
// masked forever by the others.  This watch requires EVERY
// tracked task to advance within its grace period (AND with
// grace): the watchdog is fed only while all tasks are
// inside grace, and the stale task is named for the log.
// Grace periods are generous because Discord/MQTT/TX can
// legitimately block on TLS connects, response waits and
// pacing; the point is catching a permanently wedged task,
// not policing latency.
#pragma once

#include <cstddef>
#include <cstdint>

namespace jpeqlite_alive {

class AliveWatch {
 public:
  static constexpr size_t kMaxTasks = 8;

  // Register a task; returns its slot, or -1 when full.
  int add(const char* name, uint32_t grace_ms, uint32_t now_ms) {
    if (n_ >= kMaxTasks) return -1;
    tasks_[n_] = {name, grace_ms, 0, now_ms, false};
    return static_cast<int>(n_++);
  }

  // Observe the task's current alive counter.
  void observe(int slot, uint32_t counter, uint32_t now_ms) {
    if (slot < 0 || static_cast<size_t>(slot) >= n_) return;
    Task& t = tasks_[slot];
    if (!t.seen || counter != t.counter) {
      t.counter = counter;
      t.last_change_ms = now_ms;
      t.seen = true;
    }
  }

  // True while every registered task has advanced within its
  // grace period.  Before a task's first observation its
  // grace runs from registration, so boot is not a false
  // stale.  Wrap-safe millisecond arithmetic.
  bool all_alive(uint32_t now_ms) const {
    for (size_t i = 0; i < n_; ++i) {
      if (now_ms - tasks_[i].last_change_ms > tasks_[i].grace_ms)
        return false;
    }
    return true;
  }

  // Name of the first stale task, or nullptr when all alive.
  const char* stale_name(uint32_t now_ms) const {
    for (size_t i = 0; i < n_; ++i) {
      if (now_ms - tasks_[i].last_change_ms > tasks_[i].grace_ms)
        return tasks_[i].name;
    }
    return nullptr;
  }

  uint32_t stale_age_ms(uint32_t now_ms) const {
    for (size_t i = 0; i < n_; ++i) {
      uint32_t age = now_ms - tasks_[i].last_change_ms;
      if (age > tasks_[i].grace_ms) return age;
    }
    return 0;
  }

 private:
  struct Task {
    const char* name = "";
    uint32_t grace_ms = 0;
    uint32_t counter = 0;
    uint32_t last_change_ms = 0;
    bool seen = false;
  };
  Task tasks_[kMaxTasks];
  size_t n_ = 0;
};

}  // namespace jpeqlite_alive

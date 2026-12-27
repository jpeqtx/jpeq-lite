#pragma once
// routing.hpp -- destination routing + pacing/preemption decisions
// (portable).  Mirrors current Python JPEQ behaviour
// (jpeq_tx_yakitama_40.py):
//
//   kind      LoRa   MQTT   Discord   evidence
//   J-ALERT   yes    yes    yes       _send_worker jalert branch:
//                                     _do_send_urgent + _send_discord
//   urgent    yes    yes    yes       EEW/EQ/tsunami texts are sent
//   (EEW etc)                         via _send_with_discord /
//                                     eew_send_discord_combined
//   normal    yes    yes    yes       _send_with_discord pairings
//   memorial  yes    yes    yes       send_text_batch + Discord copy
//   DM        yes    yes*   no        _send_dm_internal / plain DM;
//                                     *MQTT copy addressed to the DM
//                                     destination, same packet_id
// LoRa first, then the MQTT copy with the same packet_id
// (_send_text_internal); Discord runs on its own worker thread.
// In Lite the MQTT and Discord copies are enqueued to their own
// tasks right after SetTx is issued, so neither can delay LoRa.
//
// Pacing (Python _send_worker): split gap 5 s, urgent tail 3 s,
// normal tail 12 s, plus a further 12 s after normal/urgent/J-ALERT
// items.  Lite items are pre-split chunks, so split-vs-tail is not
// known at the send task; the pacing below keeps the tail values
// (urgent/J-ALERT 3 s, normal/memorial 12 s, DM 5 s) and -- the
// point of YNGMT's order -- pacing never holds an urgent chunk: a
// queued EEW/J-ALERT preempts pacing and goes out as soon as the
// chunk already on air finishes (one in-flight packet at most).
// Python's EEW "interrupt" is queue overtaking only; the pacing
// preemption here is deliberately stronger so an EEW does not wait
// out a normal message's tail.

#include <cstddef>
#include <cstdint>

namespace jpeq_send {

// SendKind values mirror jpeq_lite::SendKind (send_queue.h) without
// depending on it: 0 jalert, 1 urgent, 2 normal, 3 memorial, 4 dm.
struct Route {
  bool lora;
  bool mqtt;
  bool discord;
};

inline Route route_for(int send_kind, bool has_dm_target) {
  if (has_dm_target || send_kind == 4) return {true, true, false};
  if (send_kind == 3) return {true, true, true};  // memorial+Discord
  return {true, true, true};
}

inline bool is_urgent_kind(int send_kind, int priority) {
  (void)priority;  // kind alone decides the radio-urgent form;
  // tsunami (priority 3, normal kind) interrupts pacing via
  // SendItem::interrupt, not via this flag.
  return send_kind == 0 || send_kind == 1;
}

// Discord-copy urgency (2026-12-25): J/L-ALERT (1), EEW (2) and
// tsunami (3) copies never wait in heap_guard, retry once, and
// may evict a queued non-urgent copy.  Until 0.2.17 the sketch
// tested priority == 0, a value the current rank table never
// produces, so every Discord copy was non-urgent and a real
// L-ALERT line was dropped queue-full.
inline bool discord_urgent_for_priority(int priority) {
  return priority <= 3;
}

// Which queued copy an incoming urgent copy evicts: the oldest
// non-urgent one (priority > 3); only when every queued copy is
// urgent does the oldest urgent copy go.  Returns -1 for an
// empty queue.  Shared by the Discord and MQTT copy queues so
// neither drops an emergency copy while a routine copy waits.
inline int evict_index_for_urgent(const int* priorities,
                                  std::size_t count) {
  if (count == 0) return -1;
  for (std::size_t i = 0; i < count; ++i)
    if (priorities[i] > 3) return static_cast<int>(i);
  return 0;
}

// EEW-active window (2026-12-25): handling an EEW (network or
// satellite) defers R8 sweep continuation, fetch retries, OTA
// and housekeep file work for a bounded window from reception,
// not only for the milliseconds of rendering.  Millis-domain
// signed-difference compare, wrap-safe; until_ms == 0 is never
// active.
inline constexpr uint32_t kEewActiveWindowMs = 30000;
inline bool deadline_active(uint32_t now_ms, uint32_t until_ms) {
  return until_ms != 0 &&
         static_cast<int32_t>(now_ms - until_ms) < 0;
}
inline uint32_t deadline_from(uint32_t now_ms, uint32_t window_ms) {
  uint32_t until = now_ms + window_ms;
  return until == 0 ? 1 : until;  // 0 is the inactive marker
}

// Python worker waits (PARITY-DETAILS 4.3): split gap inside one
// item, then tail + worker extra wait after the last chunk:
//   urgent/J-ALERT 5 s / 3+12=15 s, normal 5 s / 12+12=24 s,
//   memorial 3 s / 12.1 s, DM 5 s / 12.1 s.
// Urgent chunks still preempt pacing entirely (stronger than
// Python, YNGMT's EEW order); non-urgent pacing matches Python.
// Between-message pacing is configurable (TX_PACING_NORMAL_MS /
// TX_PACING_URGENT_MS; defaults 8000/3000 since 2026-12-14
// (YNGMT: under 12 s, no drops; 8 s is the interval with
// 10/10 TX and return-copy arrival evidence, 2026-12-14), Python form 24000/15000 restorable
// via config).  Intra-message chunk
// pacing keeps the Python form (5 s, memorial 3 s).
inline uint32_t pacing_ms(int send_kind, bool last_chunk = true,
                          uint32_t normal_ms = 8000,
                          uint32_t urgent_ms = 3000) {
  if (!last_chunk) return send_kind == 3 ? 3000 : 5000;
  switch (send_kind) {
    case 0:  // jalert
    case 1:  // urgent
      return urgent_ms;
    default:  // normal / memorial / dm
      return normal_ms;
  }
}

// Pacing horizon after one chunk went out (2026-12-25,
// 0.2.19): the send interval and the split rule bind the
// non-emergency side only.  An interrupt chunk (J/L-ALERT,
// EEW, tsunami) leaves only the short urgent tail, and the
// next interrupt chunk ignores even that (pick_next).  A
// non-emergency chunk leaves the split gap inside its group
// and the normal interval after its last chunk, so routine
// traffic levels itself without ever delaying an emergency.
// Split form is unchanged: 200-byte chunks from
// split_for_transport, title/body order preserved, no chunk
// numbering added, and a full queue never silently discards
// the remainder of a split (send_queue overflow evicts the
// lowest-priority chunk and counts it).
inline uint32_t pacing_after_chunk(bool interrupt, int send_kind,
                                   bool last_chunk,
                                   uint32_t normal_ms = 8000,
                                   uint32_t urgent_ms = 3000) {
  if (interrupt) return urgent_ms;
  return pacing_ms(send_kind, last_chunk, normal_ms, urgent_ms);
}

// Preemption decision over the chunks the TX task is holding.
// Returns the index to send now, or -1 to keep waiting (pacing).
// Interrupt chunks always send immediately; otherwise the
// highest-priority held chunk sends once pacing has elapsed.
// FIFO within one priority (seq order).
struct HeldChunk {
  int priority;
  uint64_t seq;
  bool interrupt = false;  // J/L-ALERT, EEW, tsunami
};

inline int pick_next(const HeldChunk* held, size_t count, uint64_t now_ms,
                     uint64_t next_allowed_ms) {
  if (count == 0) return -1;
  // Interrupt (J/L rank 1, EEW rank 2, tsunami rank 3) first and
  // preempts pacing; normal items by rank (4 EQ .. 8 scheduled),
  // FIFO within one rank, and wait for pacing.
  int best = 0;
  for (size_t i = 1; i < count; ++i) {
    bool better =
        (held[i].interrupt && !held[best].interrupt) ||
        (held[i].interrupt == held[best].interrupt &&
         held[i].priority < held[best].priority) ||
        (held[i].interrupt == held[best].interrupt &&
         held[i].priority == held[best].priority &&
         held[i].seq < held[best].seq);
    if (better) best = static_cast<int>(i);
  }
  if (held[best].interrupt) return best;          // preempt pacing
  if (now_ms >= next_allowed_ms) return best;     // pacing elapsed
  return -1;
}

}  // namespace jpeq_send

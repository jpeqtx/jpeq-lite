// heap_guard.hpp -- deferral policy for non-urgent TLS work
// (Discord webhook posts, anomaly/unknown-word mail) when the
// internal heap is tight.
//
// Background (device log 2026-12-23 13:27): heap=25388,
// max_block=7668, reserve=16384, with TLS OOM (PSA -141) about
// every 30 minutes while both EEW WebSockets are held.  A
// non-urgent third-context handshake in that state either fails
// outright (and, on the Discord path, closes the held fetch
// sessions first, forcing the next polling cycle to re-handshake
// too) or succeeds by squeezing out the fetch session.  Waiting
// a bounded time for a roomier heap state -- a closed fetch
// session, a reconnect gap -- costs a non-urgent copy some
// seconds and saves two handshakes.  (Since 0.2.18 no TLS
// failure drops an EEW socket; the wait is for heap room only,
// never for an EEW route to stand aside.)
//
// Hard limits, by design:
//   * Urgent work never defers (EEW/J-ALERT Discord copies,
//     anything on the LoRa/EEW/weather path never calls this).
//   * Deferral is capped by the caller (waited_ms vs cap_ms);
//     at the cap the work proceeds whatever the heap state, so
//     nothing is held forever and queues keep draining.
//   * When either EEW WebSocket is down the handshake is only
//     the second TLS context, which the measured budget holds;
//     no deferral.
// Pure logic; host-tested in firmware/fetch_test.cpp.
#pragma once

#include <cstddef>
#include <cstdint>

namespace jpeq_fetch {

// Below this free-heap level a third TLS context is at risk
// (measured -141 states: 25-51 KiB free with both sockets up;
// the fetch session held alongside accounts for part of it).
inline constexpr size_t kHeapGuardFreeThreshold = 32768;
// Below this largest-contiguous-block level (counting the
// handshake reserve, which is released into the handshake) a
// fresh mbedTLS context cannot reliably allocate its buffers.
inline constexpr size_t kHeapGuardBlockThreshold = 12288;

// Should a non-urgent TLS handshake wait for a roomier heap?
// reserve_bytes is the currently held handshake reserve; it is
// released while the handshake runs, so the effective largest
// block is max(max_block, reserve_bytes).
inline bool heapGuardShouldDefer(bool urgent, bool both_ws_up,
                                 size_t free_heap, size_t max_block,
                                 size_t reserve_bytes,
                                 uint32_t waited_ms, uint32_t cap_ms) {
  if (urgent || !both_ws_up) return false;
  if (waited_ms >= cap_ms) return false;
  const size_t effective_block =
      max_block > reserve_bytes ? max_block : reserve_bytes;
  return free_heap < kHeapGuardFreeThreshold ||
         effective_block < kHeapGuardBlockThreshold;
}

// Reconnect stagger: add a bounded pseudo-random spread to a
// reconnect delay so MQTT / Wolfx / fetch retries that were
// knocked down together (WiFi drop, heap squeeze) do not all
// handshake in the same second.  rand32 is caller-supplied
// (esp_random() on device) so this stays pure and testable.
// spread_ms == 0 means no stagger.
inline uint32_t reconnectStaggerMs(uint32_t base_ms, uint32_t rand32,
                                   uint32_t spread_ms) {
  if (spread_ms == 0) return base_ms;
  return base_ms + (rand32 % spread_ms);
}

}  // namespace jpeq_fetch

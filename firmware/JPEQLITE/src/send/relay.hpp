#pragma once
// relay.hpp -- Meshtastic flooding-router relay (rebroadcast) logic,
// portable C++17, no Arduino.  Host-tested in firmware/send_test.cpp.
//
// Why this exists: the Python JPEQ's Meshtastic node is ordinary
// Meshtastic firmware, so it relays other nodes' packets as a
// matter of course.  Lite drives the SX1262 directly and was
// endpoint-only, so a Lite unit in place of that node silently
// removed one relay from the mesh.  This engine restores the relay
// half of the node's behaviour; the payload stays opaque (channel
// ciphertext, PKI ciphertext and other channels' packets are all
// copied byte for byte, exactly as a flooding router does -- the
// 16-byte header is the only part read or changed).
//
// Relay rules (header: to/from/id LE32, flags, channel hash,
// next_hop, relay_node; flags = hop_limit | want_ack<<3 |
// via_mqtt<<4 | hop_start<<5):
//   - never relay our own packets (from == our node);
//   - never relay a packet addressed to us (DM to us is answered
//     by the DM path, not rebroadcast);
//   - hop_limit == 0: exhausted, drop;
//   - next_hop set to a different node: directed routing chose
//     someone else, drop.  next_hop == our low byte: we were
//     chosen; relay and clear next_hop;
//   - (from, id) already seen: duplicate, drop.  If the duplicate
//     arrives while our own rebroadcast is still waiting out its
//     contention delay, the queued copy is cancelled instead
//     (another relay already covered us -- implicit ACK);
//   - otherwise queue a copy with hop_limit decremented by one
//     (hop_start, want_ack, via_mqtt preserved), relay_node set to
//     our low byte, everything else identical.
//
// Contention delay: a rebroadcast waits before going on air so
// that a better-placed relay can go first and cancel ours.
// Meshtastic weights this by SNR (a weak copy means we are far
// from the sender, so our rebroadcast extends coverage most and
// should go early; a strong copy means a near neighbour will
// probably cover the same ground).  Same shape here: delay grows
// with SNR, plus caller-supplied jitter.
//
// EEW priority is the caller's half of the contract and is
// enforced in the TX task: a queued relay is only popped when no
// urgent (EEW/J-ALERT) chunk is held, so an EEW chunk that is
// already queued always goes first; a relay already on air delays
// an EEW by at most that one packet's airtime, the same bound as
// any in-flight chunk.  Queued relays older than the stale bound
// are dropped rather than sent late into a mesh that has moved on.
//
// MQTT gateway uplink of relayed packets is the sketch's half
// (relay_tx_due: known channel hash or PKI only, via_mqtt never
// re-uplinked).  Not modelled: router-role delay shortening and
// the firmware's exact
// packet-history size/TTL.  LoRa TX was fixed 2026-12-14
// (bandwidth code) and real-node reception confirmed; real-node
// relay arrival is still to be observed (relaytest all + a
// second node; see DM-RELAY-PACE-REPORT-v0.1.md).

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace jpeq_send {

enum class RelayDecision {
  kQueued,        // rebroadcast queued (see queue_size/pop_due)
  kDisabled,      // relay toggle off
  kMalformed,     // too short / zero sender
  kOwn,           // from == our node
  kDmToUs,        // addressed to us: never rebroadcast
  kHopExhausted,  // hop_limit == 0
  kNextHopOther,  // directed at another relay
  kDuplicate,     // (from, id) already seen
  kCancelledOurs, // duplicate heard while ours queued: ours dropped
  kQueueFull,     // relay queue bound reached; packet still marked seen
};

// EEW preemption gate for the TX task: a due relay is popped only
// when no urgent (EEW/J-ALERT, priority <= 1) chunk is held.  The
// held set always contains the highest-priority queued chunks
// (pipeline pop is priority-ordered), so an EEW chunk anywhere in
// the send queue is visible here within one TX loop slice.
inline bool relay_may_transmit(bool urgent_held) { return !urgent_held; }

struct RelayCounters {
  uint32_t rx_seen = 0;        // packets offered to on_rx
  uint32_t queued = 0;
  uint32_t tx_ok = 0;
  uint32_t tx_fail = 0;
  uint32_t duplicates = 0;
  uint32_t cancelled = 0;      // implicit-ACK cancellations
  uint32_t own = 0;
  uint32_t dm_to_us = 0;
  uint32_t hop_exhausted = 0;
  uint32_t next_hop_other = 0;
  uint32_t malformed = 0;
  uint32_t disabled = 0;
  uint32_t queue_full = 0;
  uint32_t stale_dropped = 0;
};

class RelayEngine {
 public:
  // seen_capacity: (from,id) history ring.  queue_capacity:
  // pending rebroadcasts.  seen_ttl_ms: history entries older
  // than this no longer suppress (packet ids are random 32-bit,
  // so a repeat after the TTL is a new packet, not a copy).
  // stale_ms: queued rebroadcasts older than this are dropped.
  RelayEngine(size_t seen_capacity = 256, size_t queue_capacity = 16,
              uint64_t seen_ttl_ms = 600000, uint64_t stale_ms = 60000)
      : seen_capacity_(seen_capacity),
        queue_capacity_(queue_capacity),
        seen_ttl_ms_(seen_ttl_ms),
        stale_ms_(stale_ms) {}

  void set_our_node(uint32_t node) { our_node_ = node; }
  void set_enabled(bool enabled) {
    enabled_ = enabled;
    if (!enabled_) queue_.clear();  // toggling off drops pending relays
  }
  bool enabled() const { return enabled_; }
  size_t queue_size() const { return queue_.size(); }
  size_t seen_size() const { return seen_.size(); }
  const RelayCounters& counters() const { return counters_; }

  // Contention delay for a copy received at snr_x4 (SX1262 packet
  // status raw: dB = raw/4).  Weak copy -> short delay.
  static uint32_t contention_delay_ms(int8_t snr_x4, uint32_t jitter) {
    int snr_db = snr_x4 / 4;
    if (snr_db < -20) snr_db = -20;
    if (snr_db > 10) snr_db = 10;
    // 250 ms at -20 dB .. 1450 ms at +10 dB, plus 0..249 jitter.
    return static_cast<uint32_t>(250 + (snr_db + 20) * 40) +
           (jitter % 250);
  }

  // Offer one received air packet.  now_ms is monotonic (millis()).
  RelayDecision on_rx(const uint8_t* packet, size_t len, int8_t snr_x4,
                      uint32_t jitter, uint64_t now_ms) {
    ++counters_.rx_seen;
    if (!enabled_) {
      ++counters_.disabled;
      return RelayDecision::kDisabled;
    }
    if (packet == nullptr || len < 16 || len > 255) {
      ++counters_.malformed;
      return RelayDecision::kMalformed;
    }
    const uint32_t to = rd32(packet);
    const uint32_t from = rd32(packet + 4);
    const uint32_t id = rd32(packet + 8);
    const uint8_t flags = packet[12];
    const uint8_t next_hop = packet[14];
    if (from == 0) {
      ++counters_.malformed;
      return RelayDecision::kMalformed;
    }
    if (from == our_node_) {
      ++counters_.own;
      return RelayDecision::kOwn;
    }
    if (to == our_node_) {
      ++counters_.dm_to_us;
      return RelayDecision::kDmToUs;
    }
    // Duplicate check before hop/next-hop: a copy of a packet we
    // already handled is a duplicate whatever its header says now,
    // and it is the implicit-ACK signal for a queued rebroadcast.
    if (seen_contains(from, id, now_ms)) {
      for (size_t i = 0; i < queue_.size(); ++i) {
        if (queue_[i].from == from && queue_[i].id == id) {
          queue_.erase(queue_.begin() + static_cast<long>(i));
          ++counters_.cancelled;
          return RelayDecision::kCancelledOurs;
        }
      }
      ++counters_.duplicates;
      return RelayDecision::kDuplicate;
    }
    seen_add(from, id, now_ms);
    const int hop_limit = flags & 0x07;
    if (hop_limit == 0) {
      ++counters_.hop_exhausted;
      return RelayDecision::kHopExhausted;
    }
    // getLastByteOfNodeNum form: low byte 0x00 is carried as 0xFF.
    const uint8_t our_low =
        (our_node_ & 0xFF) ? static_cast<uint8_t>(our_node_ & 0xFF)
                           : static_cast<uint8_t>(0xFF);
    if (next_hop != 0 && next_hop != our_low) {
      ++counters_.next_hop_other;
      return RelayDecision::kNextHopOther;
    }
    if (queue_.size() >= queue_capacity_) {
      ++counters_.queue_full;
      return RelayDecision::kQueueFull;
    }
    Queued q;
    q.from = from;
    q.id = id;
    q.due_ms = now_ms + contention_delay_ms(snr_x4, jitter);
    q.queued_ms = now_ms;
    q.packet.assign(packet, packet + len);
    // Decrement hop_limit only; hop_start/want_ack/via_mqtt stay.
    q.packet[12] = static_cast<uint8_t>(
        (flags & ~0x07) | static_cast<uint8_t>(hop_limit - 1));
    if (next_hop == our_low) q.packet[14] = 0;  // we were the chosen hop
    q.packet[15] = our_low;                     // relay_node
    queue_.push_back(std::move(q));
    ++counters_.queued;
    return RelayDecision::kQueued;
  }

  // Pop the earliest-due rebroadcast whose contention delay has
  // elapsed.  The caller must not call this while an urgent chunk
  // is held (EEW priority); stale entries are dropped here.
  // Returns false when nothing is due.
  bool pop_due(uint64_t now_ms, std::vector<uint8_t>& packet_out,
               uint32_t& from_out, uint32_t& id_out) {
    for (size_t i = 0; i < queue_.size();) {
      if (now_ms - queue_[i].queued_ms > stale_ms_) {
        queue_.erase(queue_.begin() + static_cast<long>(i));
        ++counters_.stale_dropped;
        continue;
      }
      ++i;
    }
    int best = -1;
    for (size_t i = 0; i < queue_.size(); ++i) {
      if (queue_[i].due_ms > now_ms) continue;
      if (best < 0 || queue_[i].due_ms < queue_[best].due_ms)
        best = static_cast<int>(i);
    }
    if (best < 0) return false;
    packet_out = queue_[best].packet;
    from_out = queue_[best].from;
    id_out = queue_[best].id;
    queue_.erase(queue_.begin() + best);
    return true;
  }

  // Earliest due time of a queued relay (UINT64_MAX when empty),
  // so the TX task can bound its idle slice.
  uint64_t next_due_ms() const {
    uint64_t best = UINT64_MAX;
    for (const auto& q : queue_)
      if (q.due_ms < best) best = q.due_ms;
    return best;
  }

  void note_tx_result(bool ok) {
    if (ok) ++counters_.tx_ok; else ++counters_.tx_fail;
  }

 private:
  struct Seen {
    uint32_t from;
    uint32_t id;
    uint64_t at_ms;
  };
  struct Queued {
    uint32_t from;
    uint32_t id;
    uint64_t due_ms;
    uint64_t queued_ms;
    std::vector<uint8_t> packet;
  };

  static uint32_t rd32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
  }
  bool seen_contains(uint32_t from, uint32_t id, uint64_t now_ms) {
    for (size_t i = 0; i < seen_.size();) {
      if (now_ms - seen_[i].at_ms > seen_ttl_ms_) {
        seen_.erase(seen_.begin() + static_cast<long>(i));
        continue;
      }
      if (seen_[i].from == from && seen_[i].id == id) return true;
      ++i;
    }
    return false;
  }
  void seen_add(uint32_t from, uint32_t id, uint64_t now_ms) {
    seen_.push_back({from, id, now_ms});
    while (seen_.size() > seen_capacity_)
      seen_.erase(seen_.begin());  // oldest out
  }

  uint32_t our_node_ = 0;
  bool enabled_ = true;
  size_t seen_capacity_;
  size_t queue_capacity_;
  uint64_t seen_ttl_ms_;
  uint64_t stale_ms_;
  std::vector<Seen> seen_;
  std::vector<Queued> queue_;
  RelayCounters counters_;
};

}  // namespace jpeq_send

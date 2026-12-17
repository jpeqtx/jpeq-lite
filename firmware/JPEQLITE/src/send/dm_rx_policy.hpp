#pragma once
// dm_rx_policy.hpp -- what to do with a packet addressed to us that
// we cannot decrypt, and how often to answer NodeInfo requests.
// Portable C++17, host-tested in firmware/dm_relay_pace_test.cpp.
//
// Why this exists (real-DM readiness audit, 2026-12-14): a stock
// Meshtastic node will not send a PSK-encrypted DM to a node whose
// public key it lacks (PKI_SEND_FAIL_PUBLIC_KEY), so a real DM from
// a T1000-E is always PKI (channel hash 0).  Decrypting it needs
// the sender's public key from NodeInfo.  If we do not hold that
// key yet -- the normal first-contact case, because the peer's
// NodeInfo broadcasts go out on ITS primary channel, which need
// not be JPEQLITE -- the packet used to be dropped silently and
// every retry dropped the same way: DM could never start.
//
// Stock firmware recovery (ReliableRouter::sniffReceived): a
// want_ack packet with channel hash 0 from a node whose key is
// unknown is answered with a Routing NAK, error
// PKI_UNKNOWN_PUBKEY (35), on the receiver's primary channel
// (channels.getPrimaryIndex()).  The sender, on that NAK,
// transmits its NodeInfo to the receiver on the channel the NAK
// arrived on (sendOurNodeInfo(from, false, p->channel, true)).
// A want_ack packet to us on a channel we do not hold is answered
// NO_CHANNEL (6) the same way, so the sender stops retransmitting
// and the app shows an error instead of silence.
//
// Channel choice is the whole point (2026-12-14 10:13 JST, #eq DM
// from Cardputer !a0ca69e0, key never learned): Lite's own channel
// is JPEQLITE, but a Plai/Cardputer peer holds only its primary
// LongFast channel, so a NAK or NodeInfo request sent on JPEQLITE
// alone is undecryptable to it and no NodeInfo ever comes back.
// Lite therefore sends NAKs and NodeInfo requests on BOTH its
// primary LongFast channel (the official form, which the peer
// holds) and its own JPEQLITE channel (for a peer whose primary
// is JPEQLITE and which holds no LongFast).  The peer answers on
// whichever copy it could decrypt; both channels are decoded on
// RX (mesh_rx.hpp RxChannel), so the key is learned either way.
// Replies and ACKs instead go back on the channel the triggering
// packet arrived on, as stock firmware does (allocReply /
// sendAckNak inherit p->channel); a PKI DM has no channel, and
// stock puts its Routing ACK on the primary channel, so that ACK
// also goes on both.
//
// Deviations, stated: (1) PKI decrypt failure with a key held
// (stale key) also gets PKI_UNKNOWN_PUBKEY, not stock NO_CHANNEL,
// because the resulting fresh NodeInfo is exactly what the v3.5
// keyfix replacement needs; the log line distinguishes the two.
// (2) NAKs are throttled per sender (the header fields that
// trigger a NAK are unauthenticated cleartext, so an unthrottled
// NAK is a reflector).  (3) A hash-0 packet to us without
// want_ack gets a NodeInfo request carrying our own User+key
// (stock sends nothing; the request both prompts the peer's
// NodeInfo reply and teaches the peer our key).  (4) NAKs,
// NodeInfo requests and PKI-DM ACKs are duplicated on the own
// channel in addition to the official primary-channel copy, for
// peers whose primary is JPEQLITE; a peer holding both channels
// may answer twice, which key learning and ACK tracking absorb
// idempotently, and the per-sender throttles bound the airtime.
//
// NodeInfo want_response replies are throttled per sender: stock
// suppresses a reply if the requester was heard <12 h ago (a
// broadcast-storm guard); for DM readiness a prompt reply matters
// more, so the bound here is 60 s per sender.

#include <cstddef>
#include <cstdint>
#include <vector>

namespace jpeq_send {

// Routing.Error values used here (meshtastic mesh.proto).
inline constexpr uint32_t kRoutingErrNone = 0;
inline constexpr uint32_t kRoutingErrNoChannel = 6;
inline constexpr uint32_t kRoutingErrPkiUnknownPubkey = 35;

enum class UndecryptableAction {
  kNone,             // log only
  kNakPkiUnknown,    // Routing NAK 35: sender will send NodeInfo
  kNakNoChannel,     // Routing NAK 6: stop retransmitting
  kNodeInfoRequest,  // ask for NodeInfo (no want_ack to NAK)
};

inline const char* undecryptable_action_name(UndecryptableAction a) {
  switch (a) {
    case UndecryptableAction::kNone: return "none";
    case UndecryptableAction::kNakPkiUnknown: return "nak-pki-unknown-pubkey";
    case UndecryptableAction::kNakNoChannel: return "nak-no-channel";
    case UndecryptableAction::kNodeInfoRequest: return "nodeinfo-request";
  }
  return "?";
}

// Which of Lite's two held channels a direct (ACK / NAK /
// NodeInfo) packet goes out on: its own JPEQLITE channel, its
// primary LongFast channel, or both (primary copy first, so the
// official-form copy is queued even if the queue then fills).
enum class DirectChannel { kOwn, kPrimary, kBoth };

// Routing NAK (PKI_UNKNOWN_PUBKEY / NO_CHANNEL): stock sends it
// on the receiver's primary channel only; Lite adds its own
// channel for a peer whose primary is JPEQLITE (header comment).
inline DirectChannel nak_direct_channel() { return DirectChannel::kBoth; }

// NodeInfo request (want_response, carrying our User+key): the
// peer can only answer a request it can decrypt, and a
// Plai/Cardputer peer holds LongFast, not JPEQLITE, so the
// primary copy is the one that teaches us its key; the own copy
// covers a JPEQLITE-primary peer the same way.
inline DirectChannel nodeinfo_request_direct_channel() {
  return DirectChannel::kBoth;
}

// NodeInfo reply to a want_response request: back on the channel
// the request arrived on (stock allocReply inherits p->channel),
// so a request heard on primary is answered on primary, where
// the requester holds the channel.  rx_channel_index is
// RxPacket::channel_index (0 = own, 1 = primary, -1 = none/PKI);
// with no channel to inherit, primary is the stock default.
inline DirectChannel nodeinfo_reply_direct_channel(int rx_channel_index) {
  return rx_channel_index == 0 ? DirectChannel::kOwn
                               : DirectChannel::kPrimary;
}

// Routing ACK for a wantAck packet addressed to us: on the
// channel it arrived on (stock sendAckNak inherits p->channel).
// A PKI DM arrives with no channel (index -1); stock ACKs it on
// the primary channel, and Lite adds its own channel for a
// JPEQLITE-primary sender, which otherwise retransmits a DM we
// already answered.
inline DirectChannel ack_direct_channel(int rx_channel_index) {
  if (rx_channel_index == 0) return DirectChannel::kOwn;
  if (rx_channel_index > 0) return DirectChannel::kPrimary;
  return DirectChannel::kBoth;
}

class DmRxPolicy {
 public:
  // Throttles (seconds).  NAK: at most one per sender per
  // nak_interval; a sender retrying after its retransmit timeout
  // still gets a NAK if the first was lost.  NodeInfo request and
  // NodeInfo reply: at most one per sender per interval.
  explicit DmRxPolicy(double nak_interval_sec = 15.0,
                      double nodeinfo_req_interval_sec = 60.0,
                      double nodeinfo_reply_interval_sec = 60.0)
      : nak_interval_(nak_interval_sec),
        req_interval_(nodeinfo_req_interval_sec),
        reply_interval_(nodeinfo_reply_interval_sec) {}

  // Decide for one undecryptable packet.  Only packets addressed
  // to us (to_us) ever produce an action; other-channel broadcast
  // and other nodes' DMs are relay traffic, not ours to answer.
  UndecryptableAction on_undecryptable(bool to_us, uint8_t channel_hash,
                                       bool want_ack, uint32_t sender,
                                       double now_sec) {
    if (!to_us || sender == 0) return UndecryptableAction::kNone;
    if (channel_hash == 0) {  // PKI-shaped DM to us
      if (want_ack) {
        return throttled(nak_last_, sender, now_sec, nak_interval_)
                   ? UndecryptableAction::kNone
                   : UndecryptableAction::kNakPkiUnknown;
      }
      return throttled(req_last_, sender, now_sec, req_interval_)
                 ? UndecryptableAction::kNone
                 : UndecryptableAction::kNodeInfoRequest;
    }
    // Channel we do not hold (e.g. the peer's primary channel).
    if (!want_ack) return UndecryptableAction::kNone;
    return throttled(nak_last_, sender, now_sec, nak_interval_)
               ? UndecryptableAction::kNone
               : UndecryptableAction::kNakNoChannel;
  }

  // True (and stamps) at most once per sender per request
  // interval.  Used alongside the PKI NAK: real-device evidence
  // 2026-12-14 05:54 JST showed repeated NAKs alone did not make
  // the sender's NodeInfo reach us (key never learned, DM kept
  // failing), so we also actively request NodeInfo (on primary +
  // own channel, nodeinfo_request_direct_channel below), which
  // stock firmware answers directed to us.
  bool should_request_nodeinfo(uint32_t sender, double now_sec) {
    if (sender == 0) return false;
    return !throttled(req_last_, sender, now_sec, req_interval_);
  }

  // True (and stamps) at most once per sender per reply interval.
  bool should_reply_nodeinfo(uint32_t sender, double now_sec) {
    if (sender == 0) return false;
    return !throttled(reply_last_, sender, now_sec, reply_interval_);
  }

 private:
  struct Stamp {
    uint32_t sender;
    double at;
  };
  // True if sender acted within interval; otherwise stamps now.
  static bool throttled(std::vector<Stamp>& stamps, uint32_t sender,
                        double now_sec, double interval) {
    for (auto& s : stamps) {
      if (s.sender == sender) {
        if (now_sec - s.at < interval) return true;
        s.at = now_sec;
        return false;
      }
    }
    stamps.push_back({sender, now_sec});
    if (stamps.size() > 64) stamps.erase(stamps.begin());
    return false;
  }

  double nak_interval_;
  double req_interval_;
  double reply_interval_;
  std::vector<Stamp> nak_last_;
  std::vector<Stamp> req_last_;
  std::vector<Stamp> reply_last_;
};

}  // namespace jpeq_send

// dm_relay_pace_test.cpp -- host tests for real-DM readiness
// (undecryptable-packet policy, NodeInfo request/reply forms,
// Routing NAK), relay EEW preemption modelling, and pacetest
// scheduling.  Portable headers only; no Arduino.
// Build & run: firmware/run_dm_relay_pace_test.sh
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "send/dm_rx_policy.hpp"
#include "send/mesh_packet.hpp"
#include "send/mesh_rx.hpp"
#include "send/pace_test.hpp"
#include "send/relay.hpp"
#include "send/routing.hpp"

using namespace jpeq_send;

static int g_pass = 0, g_fail = 0;
#define CHECK(cond)                                                     \
  do {                                                                  \
    if (cond) { ++g_pass; } else {                                      \
      ++g_fail;                                                         \
      std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);       \
    }                                                                   \
  } while (0)
#define CHECK_STR(a, b)                                                 \
  do {                                                                  \
    std::string va_ = (a), vb_ = (b);                                   \
    if (va_ == vb_) { ++g_pass; } else {                                \
      ++g_fail;                                                         \
      std::printf("FAIL %s:%d\n  got: %s\n  exp: %s\n", __FILE__,      \
                  __LINE__, va_.c_str(), vb_.c_str());                  \
    }                                                                   \
  } while (0)

static std::vector<uint8_t> air_packet(uint32_t to, uint32_t from,
                                       uint32_t id, uint8_t flags,
                                       uint8_t hash, uint8_t next_hop,
                                       size_t payload_len) {
  std::vector<uint8_t> p(16 + payload_len, 0xAB);
  auto put32 = [&p](size_t at, uint32_t v) {
    for (int i = 0; i < 4; ++i)
      p[at + i] = static_cast<uint8_t>((v >> (8 * i)) & 0xFF);
  };
  put32(0, to);
  put32(4, from);
  put32(8, id);
  p[12] = flags;
  p[13] = hash;
  p[14] = next_hop;
  p[15] = 0;
  return p;
}

int main() {
  const uint32_t kUs = 0x11223344;
  const uint32_t kPeer = 0xAABBCCDD;

  // ---- decode classification: PKI undecryptable vs other channel
  {
    // Hash 0 to us, PKI callback fails (unknown sender key).
    auto pki = air_packet(kUs, kPeer, 42, 0x6B, 0, 0, 40);
    auto rx = decode_rx_packet(
        pki.data(), pki.size(), kUs, 0x57, nullptr,
        [](const RxHeader&, const uint8_t*, size_t,
           std::vector<uint8_t>&) {
          return std::optional<std::vector<uint8_t>>{};
        });
    CHECK(rx.kind == RxKind::kPkiUndecryptable);
    CHECK(rx.is_dm_to_us && rx.header.want_ack());
    // Hash 0 to another node: not ours to answer.
    auto other = air_packet(0x99887766, kPeer, 43, 0x63, 0, 0, 40);
    auto rx2 = decode_rx_packet(other.data(), other.size(), kUs, 0x57,
                                nullptr, nullptr);
    CHECK(rx2.kind == RxKind::kNotForUs);
    // Foreign channel hash to us / broadcast.
    auto foreign = air_packet(kUs, kPeer, 44, 0x63, 0x12, 0, 40);
    auto rx3 = decode_rx_packet(foreign.data(), foreign.size(), kUs,
                                0x57, nullptr, nullptr);
    CHECK(rx3.kind == RxKind::kOtherChannel && rx3.is_dm_to_us);
    auto bcast = air_packet(0xFFFFFFFFu, kPeer, 45, 0x63, 0x12, 0, 40);
    auto rx4 = decode_rx_packet(bcast.data(), bcast.size(), kUs, 0x57,
                                nullptr, nullptr);
    CHECK(rx4.kind == RxKind::kOtherChannel && !rx4.is_dm_to_us);
  }

  // ---- undecryptable policy: NAK / request / throttle
  {
    using A = UndecryptableAction;
    DmRxPolicy pol;
    // First-contact PKI DM, want_ack: NAK PKI_UNKNOWN_PUBKEY.
    CHECK(pol.on_undecryptable(true, 0, true, kPeer, 1000.0) ==
          A::kNakPkiUnknown);
    // Retransmit inside the throttle: no second NAK (reflector).
    CHECK(pol.on_undecryptable(true, 0, true, kPeer, 1005.0) ==
          A::kNone);
    // After the interval (NAK may have been lost): NAK again.
    CHECK(pol.on_undecryptable(true, 0, true, kPeer, 1016.0) ==
          A::kNakPkiUnknown);
    // A different sender is not throttled by the first.
    CHECK(pol.on_undecryptable(true, 0, true, 0x12345678, 1017.0) ==
          A::kNakPkiUnknown);
    // No want_ack: NodeInfo request instead, throttled 60 s.
    DmRxPolicy pol2;
    CHECK(pol2.on_undecryptable(true, 0, false, kPeer, 0.0) ==
          A::kNodeInfoRequest);
    CHECK(pol2.on_undecryptable(true, 0, false, kPeer, 30.0) ==
          A::kNone);
    CHECK(pol2.on_undecryptable(true, 0, false, kPeer, 61.0) ==
          A::kNodeInfoRequest);
    // Foreign channel to us: NO_CHANNEL only with want_ack.
    CHECK(pol2.on_undecryptable(true, 0x12, true, kPeer, 100.0) ==
          A::kNakNoChannel);
    CHECK(pol2.on_undecryptable(true, 0x12, false, kPeer, 200.0) ==
          A::kNone);
    // Not addressed to us: never act.
    CHECK(pol2.on_undecryptable(false, 0, true, kPeer, 300.0) ==
          A::kNone);
    CHECK(pol2.on_undecryptable(false, 0x12, true, kPeer, 300.0) ==
          A::kNone);
    // Active NodeInfo request alongside PKI NAK, throttled 60 s.
    DmRxPolicy pol3;
    CHECK(pol3.should_request_nodeinfo(kPeer, 0.0));
    CHECK(!pol3.should_request_nodeinfo(kPeer, 30.0));
    CHECK(pol3.should_request_nodeinfo(0x12345678, 30.0));
    CHECK(pol3.should_request_nodeinfo(kPeer, 61.0));
    CHECK(!pol3.should_request_nodeinfo(0, 100.0));
    // NodeInfo reply throttle, per sender.
    CHECK(pol2.should_reply_nodeinfo(kPeer, 400.0));
    CHECK(!pol2.should_reply_nodeinfo(kPeer, 430.0));
    CHECK(pol2.should_reply_nodeinfo(0x12345678, 430.0));
    CHECK(pol2.should_reply_nodeinfo(kPeer, 461.0));
  }

  // ---- Routing NAK + NodeInfo request/reply wire forms
  {
    auto nak = build_data_routing_error(777, kRoutingErrPkiUnknownPubkey);
    auto nakd = parse_data(nak.data(), nak.size());
    CHECK(nakd && nakd->portnum == kPortRouting);
    CHECK(nakd && nakd->request_id == 777);
    auto err = parse_routing_error(nakd->payload.data(),
                                   nakd->payload.size());
    CHECK(err && *err == 35);
    // NAK wire form: error_reason is field 3 (tag 0x18), not field 1.
    CHECK(nakd && nakd->payload.size() == 2 &&
          nakd->payload[0] == 0x18 && nakd->payload[1] == 35);
    // Official on-air form parses: 18 06 = NO_CHANNEL.
    const uint8_t official_nak[2] = {0x18, 0x06};
    auto oerr = parse_routing_error(official_nak, 2);
    CHECK(oerr && *oerr == 6);
    auto nak2 = build_data_routing_error(778, kRoutingErrNoChannel);
    auto nak2d = parse_data(nak2.data(), nak2.size());
    auto err2 = parse_routing_error(nak2d->payload.data(),
                                    nak2d->payload.size());
    CHECK(err2 && *err2 == 6);

    uint8_t key[32];
    for (int i = 0; i < 32; ++i) key[i] = static_cast<uint8_t>(i);
    // Request form: want_response set, carries our User+key.
    auto req = build_data_nodeinfo_with_key("!11223344", "JPEQLITE",
                                            "JPLT", 81, key, 32, true);
    auto reqd = parse_data(req.data(), req.size());
    CHECK(reqd && reqd->portnum == kPortNodeInfo);
    CHECK(reqd && reqd->want_response);
    CHECK(reqd && reqd->bitfield == 3);  // want_response form
    auto info = parse_nodeinfo(reqd->payload.data(),
                               reqd->payload.size());
    CHECK(info && info->public_key.size() == 32);
    CHECK(info && info->role == 0);
    CHECK(info && info->has_is_unmessagable && !info->is_unmessagable);
    CHECK_STR(info->long_name, "JPEQLITE");
    // Reply/broadcast form: want_response clear.
    auto rep = build_data_nodeinfo_with_key("!11223344", "JPEQLITE",
                                            "JPLT", 81, key, 32);
    auto repd = parse_data(rep.data(), rep.size());
    CHECK(repd && !repd->want_response);
    CHECK(repd && repd->bitfield == 1);  // broadcast/reply form
    // Empty-payload request (stock app form) still parses.
    auto bare = build_data_nodeinfo_request();
    auto bared = parse_data(bare.data(), bare.size());
    CHECK(bared && bared->want_response && bared->payload.empty());
    CHECK(bared && bared->bitfield == 3);
  }

  // ---- direct-packet channel choice (2026-12-14 Cardputer DM:
  // NAK + NodeInfo request on JPEQLITE only, peer holding only
  // LongFast could decrypt neither, key never learned)
  {
    using DC = DirectChannel;
    // Official form is the primary channel; Lite adds its own.
    CHECK(nak_direct_channel() == DC::kBoth);
    CHECK(nodeinfo_request_direct_channel() == DC::kBoth);
    // Replies inherit the arrival channel (0 own, 1 primary);
    // no channel (PKI) defaults to primary for a NodeInfo reply.
    CHECK(nodeinfo_reply_direct_channel(0) == DC::kOwn);
    CHECK(nodeinfo_reply_direct_channel(1) == DC::kPrimary);
    CHECK(nodeinfo_reply_direct_channel(-1) == DC::kPrimary);
    // ACK inherits arrival channel; PKI DM ACK goes on both.
    CHECK(ack_direct_channel(0) == DC::kOwn);
    CHECK(ack_direct_channel(1) == DC::kPrimary);
    CHECK(ack_direct_channel(-1) == DC::kBoth);
  }

  // ---- primary-channel copies are decryptable by a peer holding
  // only LongFast; own-channel copies are not (the root cause)
  {
    MeshConfig primary;
    primary.from_node = kUs;
    primary.channel_name = "LongFast";
    expand_psk("AQ==", primary.key);
    primary.hash = channel_hash(primary.channel_name, primary.key);
    AesEncrypt primary_aes;
    CHECK(primary_aes.set_key(primary.key.data(), primary.key.size()));
    MeshConfig own;
    own.from_node = kUs;
    own.channel_name = "JPEQLITE";
    expand_psk("AQ==", own.key);
    own.hash = channel_hash(own.channel_name, own.key);
    AesEncrypt own_aes;
    CHECK(own_aes.set_key(own.key.data(), own.key.size()));
    CHECK(primary.hash != own.hash);
    // The peer's receiver: primary LongFast only.
    AesEncrypt peer_aes;
    CHECK(peer_aes.set_key(primary.key.data(), primary.key.size()));
    const RxChannel peer_channels[1] = {{primary.hash, &peer_aes}};

    // NAK on primary: peer decodes it, error 35, request_id kept,
    // so stock firmware answers with its NodeInfo on primary.
    auto nak_data =
        build_data_routing_error(4242, kRoutingErrPkiUnknownPubkey);
    auto nak_air = build_air_packet(primary, primary_aes, kPeer, 9001,
                                    false, nak_data);
    CHECK(nak_air.size() > 16 && nak_air[13] == primary.hash);
    auto nak_rx = decode_rx_packet(nak_air.data(), nak_air.size(),
                                   kPeer, peer_channels, 1, nullptr);
    CHECK(nak_rx.kind == RxKind::kChannel);
    CHECK(nak_rx.is_dm_to_us && nak_rx.channel_index == 0);
    CHECK(nak_rx.data.portnum == kPortRouting);
    CHECK(nak_rx.data.request_id == 4242);
    auto nak_err = parse_routing_error(nak_rx.data.payload.data(),
                                       nak_rx.data.payload.size());
    CHECK(nak_err && *nak_err == 35);
    // The same NAK on the own channel is invisible to that peer.
    auto nak_own_air = build_air_packet(own, own_aes, kPeer, 9002,
                                        false, nak_data);
    auto nak_own_rx = decode_rx_packet(
        nak_own_air.data(), nak_own_air.size(), kPeer, peer_channels,
        1, nullptr);
    CHECK(nak_own_rx.kind == RxKind::kOtherChannel);

    // NodeInfo request on primary: peer decodes want_response and
    // our public key (and replies with its own NodeInfo+key).
    uint8_t key[32];
    for (int i = 0; i < 32; ++i) key[i] = static_cast<uint8_t>(0xA0 + i);
    auto req_data = build_data_nodeinfo_with_key(
        "!11223344", "JPEQLITE", "JPLT", 81, key, 32, true);
    auto req_air = build_air_packet(primary, primary_aes, kPeer, 9003,
                                    true, req_data);
    auto req_rx = decode_rx_packet(req_air.data(), req_air.size(),
                                   kPeer, peer_channels, 1, nullptr);
    CHECK(req_rx.kind == RxKind::kChannel && req_rx.data.want_response);
    auto req_info = parse_nodeinfo(req_rx.data.payload.data(),
                                   req_rx.data.payload.size());
    CHECK(req_info && req_info->public_key.size() == 32);
    CHECK(req_info && req_info->public_key[0] == 0xA0 &&
          req_info->public_key[31] == 0xBF);

    // Peer's NodeInfo reply on primary reaches Lite's two-channel
    // RX as channel_index 1 with the key to learn.
    MeshConfig peer_cfg = primary;
    peer_cfg.from_node = kPeer;
    AesEncrypt peer_tx_aes;
    CHECK(peer_tx_aes.set_key(primary.key.data(), primary.key.size()));
    uint8_t peer_key[32];
    for (int i = 0; i < 32; ++i)
      peer_key[i] = static_cast<uint8_t>(0x40 + i);
    auto rep_data = build_data_nodeinfo_with_key(
        "!aabbccdd", "Cardputer", "CARD", 0, peer_key, 32);
    auto rep_air = build_air_packet(peer_cfg, peer_tx_aes, kUs, 9004,
                                    false, rep_data);
    AesEncrypt lite_own_aes, lite_primary_aes;
    CHECK(lite_own_aes.set_key(own.key.data(), own.key.size()));
    CHECK(lite_primary_aes.set_key(primary.key.data(),
                                   primary.key.size()));
    const RxChannel lite_channels[2] = {{own.hash, &lite_own_aes},
                                        {primary.hash,
                                         &lite_primary_aes}};
    auto rep_rx = decode_rx_packet(rep_air.data(), rep_air.size(), kUs,
                                   lite_channels, 2, nullptr);
    CHECK(rep_rx.kind == RxKind::kChannel);
    CHECK(rep_rx.channel_index == 1);  // primary
    auto rep_info = parse_nodeinfo(rep_rx.data.payload.data(),
                                   rep_rx.data.payload.size());
    CHECK(rep_info && rep_info->public_key.size() == 32);
    CHECK(rep_info && rep_info->public_key[0] == 0x40);
  }

  // ---- relay: EEW preemption model of the TX task order
  {
    // A due relay is held while an urgent chunk is held, and the
    // urgent chunk is picked ahead of pacing and normal chunks.
    RelayEngine e;
    e.set_our_node(kUs);
    auto p = air_packet(0xFFFFFFFFu, kPeer, 200, 0x62, 0x57, 0, 4);
    CHECK(e.on_rx(p.data(), p.size(), -80, 0, 0) ==
          RelayDecision::kQueued);  // due at 250 ms
    std::vector<uint8_t> out;
    uint32_t from = 0, id = 0;
    // t=300: relay due, but EEW held -> gate closed, relay kept.
    bool urgent_held = true;
    CHECK(!relay_may_transmit(urgent_held));
    HeldChunk held[] = {{5, 1}, {2, 2, true}};  // weather, EEW
    CHECK(pick_next(held, 2, 300, 999999) == 1);  // EEW first
    // EEW sent; gate opens; relay still due and goes out hop-1.
    urgent_held = false;
    CHECK(relay_may_transmit(urgent_held));
    CHECK(e.pop_due(300, out, from, id) && id == 200);
    CHECK((out[12] & 0x07) == 1);  // hop 2 -> 1
    // J-ALERT (priority 0) likewise preempts a due relay.
    auto p2 = air_packet(0xFFFFFFFFu, kPeer, 201, 0x62, 0x57, 0, 4);
    CHECK(e.on_rx(p2.data(), p2.size(), -80, 0, 1000) ==
          RelayDecision::kQueued);
    HeldChunk held2[] = {{7, 3}, {1, 4, true}};  // DM reply, J-ALERT
    CHECK(pick_next(held2, 2, 2000, 999999) == 1);
    CHECK(!relay_may_transmit(true));
    CHECK(e.pop_due(2000, out, from, id) && id == 201);
  }

  // ---- pacetest: argument parsing
  {
    PacePlan plan;
    CHECK(parse_pace_args("", plan) && plan.total == 20 &&
          plan.interval_ms == 5000);
    CHECK(parse_pace_args("10", plan) && plan.total == 10 &&
          plan.interval_ms == 5000);
    CHECK(parse_pace_args("30 3000", plan) && plan.total == 30 &&
          plan.interval_ms == 3000);
    CHECK(parse_pace_args("1 1000", plan));
    CHECK(parse_pace_args("100 60000", plan));
    CHECK(!parse_pace_args("0", plan));
    CHECK(!parse_pace_args("101", plan));
    CHECK(!parse_pace_args("10 999", plan));
    CHECK(!parse_pace_args("10 60001", plan));
    CHECK(!parse_pace_args("abc", plan));
    CHECK(!parse_pace_args("10 3000 extra", plan));
  }

  // ---- pacetest: scheduling grid, lateness, EEW abort
  {
    using P = PaceTest::Poll;
    PaceTest pace;
    CHECK(pace.poll(0, false) == P::kIdle);
    pace.start({3, 5000}, 10000, "041500");
    CHECK(pace.active() && pace.index() == 1);
    CHECK_STR(pace.text(), "[[TEST]] pacetest 041500 1/3");
    CHECK(pace.poll(10000, false) == P::kSend);  // first immediate
    CHECK(!pace.note_sent(10000, true));
    CHECK(pace.poll(14999, false) == P::kWait);
    CHECK(pace.poll(15000, false) == P::kSend);
    // Sent 2 s late (CAD): next grid point unchanged (20000).
    CHECK(!pace.note_sent(17000, true));
    CHECK(pace.due_ms() == 20000);
    CHECK(pace.late_max_ms() == 2000);
    CHECK_STR(pace.text(), "[[TEST]] pacetest 041500 3/3");
    CHECK(pace.note_sent(20000, false));  // last, TX failed
    CHECK(!pace.active() && pace.sent() == 3 && pace.failed() == 1);
    CHECK(pace.poll(30000, false) == P::kIdle);

    // Overrun by more than an interval: resync, no burst.
    PaceTest pace2;
    pace2.start({5, 2000}, 0, "T");
    CHECK(pace2.poll(0, false) == P::kSend);
    pace2.note_sent(0, true);          // due 2000
    CHECK(pace2.poll(9000, false) == P::kSend);
    pace2.note_sent(9000, true);       // grid 4000 <= now: resync
    CHECK(pace2.due_ms() == 11000);
    CHECK(pace2.poll(9000, false) == P::kWait);

    // EEW abort: remaining chunks cancelled, reported once.
    PaceTest pace3;
    pace3.start({20, 5000}, 0, "T");
    pace3.note_sent(0, true);
    CHECK(pace3.poll(1000, true) == P::kAbortedEew);
    CHECK(!pace3.active() && pace3.sent() == 1);
    CHECK(pace3.poll(6000, false) == P::kIdle);
    // Urgent at the very first poll also aborts (nothing sent).
    PaceTest pace4;
    pace4.start({20, 5000}, 0, "T");
    CHECK(pace4.poll(0, true) == P::kAbortedEew);
    CHECK(pace4.sent() == 0);
    // Manual stop.
    PaceTest pace5;
    pace5.start({20, 5000}, 0, "T");
    pace5.stop();
    CHECK(pace5.poll(0, false) == P::kIdle);
  }

  std::printf("dm_relay_pace_test: %d passed, %d failed\n", g_pass,
              g_fail);
  return g_fail == 0 ? 0 : 1;
}

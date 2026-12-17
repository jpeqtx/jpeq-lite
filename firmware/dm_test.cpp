// dm_test.cpp -- DM query parity tests.  Expected strings are the
// Python JPEQ forms (jpeq_tx_yakitama_39.py build_*_reply_lines /
// parse_dm_command; test_dm_commands36.py cases mirrored).
// Build & run: firmware/run_dm_test.sh
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "jpeq_lite/dm_query.h"
#include "pipeline.hpp"
#include "send/mesh_rx.hpp"
#include "send/node_db.hpp"
#include "send/pki.hpp"

using namespace jpeq_lite;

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

static DmState sampleState() {
  DmState st;
  st.eq_history = {
      {"2026/12/05 23:14", "Off Miyagi", true, true, 5.8, 40, 551},
      {"2026/12/05 22:00", "Miyagi", true, true, 4.0, 30, 551},
      {"2026/12/05 21:00", "Off East of Miyagi", true, true, 6.5, 50, 554},
      {"2026/12/05 20:00", "Tokyo", true, true, 3.2, 20, 551},
  };
  st.tsu_history = {
      {"2026/12/05 23:20",
       {"[[TSUNAMI WR]] 2026/12/05 23:20",
        "[TSUNAMI ADVISORY] Miyagi Coast|Iwate Coast"}},
      {"2026/12/04 10:00",
       {"[[TSUNAMI WR]] 2026/12/04 10:00", "[[TSUNAMI WR]] <ALL LIFTED>"}},
  };
  DmWxArea tokyo{"Tokyo Region, TOKYO",
                 {{"03", 3, "Heavy Rain Warning", "05:12"},
                  {"14", 2, "Flood Advisory", "04:48"}}};
  DmWxArea ogasawara{"Ogasawara Islands, TOKYO",
                     {{"14", 2, "Flood Advisory", ""}}};
  st.wx_areas = {tokyo, ogasawara};
  st.typhoons = {{"24", "KAMURI",
                  "[TY No.24] KAMURI|Position:(18.2N, 131.5E)|"
                  "Central Pressure:950hPa|Max Sustained Winds:40m/s"}};
  st.rivers = {{"Tama River", "TOKYO", 3, "05:30"},
               {"Arakawa River", "SAITAMA", 2, ""}};
  st.volcanoes = {{"Sakurajima", 3}, {"Mt. Aso", 2}};
  st.marine = {{"[MW] <Lv.3> Storm", "Off Kushiro"},
               {"[MW] <Lv.3> Storm", "Off Sanriku, Eastern Part"},
               {"[MW] Icing", "Waters East of Sakhalin"}};
  return st;
}

static std::vector<std::string> reply(const char* text,
                                      const DmState& st) {
  auto cmd = parseDmCommand(text);
  if (!cmd) return {};
  return buildDmReplyLines(*cmd, st, "2026/12/06 06:40");
}

int main() {
  DmState st = sampleState();
  DmState empty;

  // ---- parsing ----
  CHECK(parseDmCommand("#EQ").has_value());
  CHECK(parseDmCommand("#eq5 i4 m5 OFF SANRIKU").has_value());
  CHECK(parseDmCommand("hello").has_value() == false);
  CHECK(parseDmCommand("#EQ0").has_value() == false);
  CHECK(parseDmCommand("#EQx").has_value() == false);
  CHECK(parseDmCommand("#TY now").has_value() == false);
  CHECK(parseDmCommand("#MW").has_value());
  CHECK(parseDmCommand("#mw Kushiro").has_value());
  CHECK(parseDmCommand("#WX L0").has_value() == false);
  CHECK(parseDmCommand("#EQ I9").has_value() == false);
  CHECK(parseDmCommand("#EQ M5.x").has_value() == false);
  CHECK(parseDmCommand("").has_value() == false);
  {
    auto c = parseDmCommand("#EQ99");
    CHECK(c && c->count == 10);  // capped, Python DM_MAX_COUNT
    auto w = parseDmCommand("#WX");
    CHECK(w && w->level == 3);   // omitted level defaults L3+
    auto e = parseDmCommand("#eq m4.5 i5- off miyagi");
    CHECK(e && e->min_scale == 45 && e->min_mag && *e->min_mag == 4.5);
    CHECK(e && e->place == "off miyagi");
  }

  // ---- #EQ ----
  {
    auto lines = reply("#EQ", st);
    CHECK(lines.size() == 2);  // 554 skipped, I2 below default I3
    CHECK_STR(lines[0],
              "[[EQ HISTORY]] 2026/12/05 23:14 Off Miyagi | M:5.8 | I:4");
    CHECK_STR(lines[1],
              "[[EQ HISTORY]] 2026/12/05 22:00 Miyagi | M:4 | I:3");
    auto off = reply("#EQ Off Miyagi", st);
    CHECK(off.size() == 1);
    auto cond = reply("#EQ I4 M5 Off Sanriku", st);
    CHECK(cond.size() == 1);
    CHECK_STR(cond[0],
              "[[EQ HISTORY]] No earthquakes matched: I>=4, M>=5, "
              "Off Sanriku");
    auto none = reply("#EQ", empty);
    CHECK_STR(none[0],
              "[[EQ HISTORY]] No recent earthquakes with intensity >= 3");
  }

  // ---- #WX ----
  {
    auto lines = reply("#WX Tokyo", st);
    CHECK(lines.size() == 2);
    CHECK_STR(lines[0], "[[WEATHER WARNING]] 2026/12/06 06:40");
    CHECK_STR(lines[1],
              "Tokyo Region, TOKYO|L:3 Heavy Rain Warning since 05:12");
    auto l2 = reply("#wx l2 Tokyo", st);
    CHECK(l2.size() == 3);  // both Tokyo areas at L2+
    CHECK_STR(l2[1],
              "Tokyo Region, TOKYO|L:3 Heavy Rain Warning since 05:12|"
              "L:2 Flood Advisory since 04:48");
    auto none = reply("#WX L2 Nowhere", st);
    CHECK_STR(none[0],
              "[[WEATHER WARNING]] No active warnings: Nowhere, "
              "Level >= 2");
    auto none2 = reply("#WX", empty);
    CHECK_STR(none2[0],
              "[[WEATHER WARNING]] No active warnings: Level >= 3");
  }

  // ---- #TSU ----
  {
    auto lines = reply("#TSU", st);
    CHECK(lines.size() == 4);
    CHECK_STR(lines[1], "[TSUNAMI ADVISORY] Miyagi Coast|Iwate Coast");
    auto one = reply("#TSU1", st);
    CHECK(one.size() == 2);
    auto place = reply("#TSU Iwate", st);
    CHECK(place.size() == 2);
    auto none = reply("#TSU", empty);
    CHECK_STR(none[0], "[[TSUNAMI WR]] No tsunami warnings in history");
    auto none_p = reply("#TSU Chiba", st);
    CHECK_STR(none_p[0],
              "[[TSUNAMI WR]] No tsunami warnings in history: Chiba");
  }

  // ---- #TY / #FLD / #VOL ----
  {
    auto ty = reply("#TY", st);
    CHECK(ty.size() == 2);
    CHECK_STR(ty[0], "[[TYPHOON INFO]] 2026/12/06 06:40 (Q.3h)");
    CHECK_STR(ty[1], "[TY No.24] KAMURI | 18.2N 131.5E | 950hPa | "
                     "Max 40m/s");
    CHECK_STR(reply("#TY", empty)[0],
              "[[TYPHOON INFO]] No active typhoons");
    auto fld = reply("#FLD Tama", st);
    CHECK(fld.size() == 2);
    CHECK_STR(fld[1], "Tama River | WARNING Level | since 05:30");
    // River name wins over prefecture substring (SAITAMA contains tama).
    CHECK(reply("#FLD tama", st).size() == 2);
    CHECK_STR(reply("#FLD", empty)[0],
              "[[RIVER FLOOD]] No active river flood warnings");
    auto vol = reply("#VOL Sakurajima", st);
    CHECK(vol.size() == 1);
    CHECK_STR(vol[0],
              "[[VOLCANO WR]] 2026/12/06 06:40 | Sakurajima | Level 3");
    CHECK_STR(reply("#VOL", empty)[0],
              "[[VOLCANO WR]] No active volcano warnings");
  }

  // ---- #MW ----
  {
    auto lines = reply("#MW", st);
    CHECK(lines.size() == 3);
    CHECK_STR(lines[0], "[[MARINE WARNING]] 2026/12/06 06:40");
    CHECK_STR(lines[1],
              "[MW] <Lv.3> Storm: Off Kushiro | "
              "Off Sanriku, Eastern Part");
    CHECK_STR(lines[2], "[MW] Icing: Waters East of Sakhalin");
    auto one = reply("#MW Kushiro", st);
    CHECK(one.size() == 2);
    CHECK_STR(one[1], "[MW] <Lv.3> Storm: Off Kushiro");
    auto none = reply("#MW Nowhere", st);
    CHECK_STR(none[0],
              "[[MARINE WARNING]] No active marine warnings: Nowhere");
    auto empty_lines = reply("#MW", empty);
    CHECK_STR(empty_lines[0],
              "[[MARINE WARNING]] No active marine warnings");
  }

  // ---- gate: dedup + cooldown ----
  {
    DmGate gate;
    CHECK(gate.check(0x1111, 42, 1000.0) == DmGate::Decision::kAccept);
    CHECK(gate.check(0x1111, 42, 1001.0) ==
          DmGate::Decision::kDuplicate);
    CHECK(gate.check(0x1111, 43, 1030.0) ==
          DmGate::Decision::kCooldown);
    CHECK(gate.check(0x2222, 43, 1030.0) == DmGate::Decision::kAccept);
    CHECK(gate.check(0x1111, 44, 1061.0) == DmGate::Decision::kAccept);
    // packet_id 0 skips dedup (Python `if packet_id:`).
    CHECK(gate.check(0x3333, 0, 2000.0) == DmGate::Decision::kAccept);
    CHECK(gate.check(0x3333, 0, 2070.0) == DmGate::Decision::kAccept);
  }

  // ---- history store round-trip + caps ----
  {
    DmHistoryStore store;
    for (int i = 0; i < 260; ++i) {
      DmEqEvent ev;
      ev.time = "2026/12/05 00:" + std::to_string(i % 60);
      ev.epicenter_en = "Place" + std::to_string(i);
      ev.magnitude = 4.5;
      ev.max_scale = 30;
      store.addEq(ev);
    }
    CHECK(store.eq().size() == 250);
    store.addTsu({"2026/12/05 23:20", {"[[TSUNAMI WR]] x", "line|two"}});
    std::string text = store.serialize();
    DmHistoryStore back;
    back.deserialize(text);
    CHECK(back.eq().size() == 250);
    CHECK(back.tsu().size() == 1);
    CHECK_STR(back.tsu()[0].lines[1], "line|two");
    CHECK_STR(back.eq()[0].epicenter_en, store.eq()[0].epicenter_en);
  }

  // ---- mesh RX: channel DM decode round-trip ----
  {
    using namespace jpeq_send;
    MeshConfig cfg;
    cfg.from_node = 0xAAAA0001;
    cfg.channel_name = "JPEQLITE";
    expand_psk("AQ==", cfg.key);  // channel key since 2026-12-14
    cfg.hash = channel_hash(cfg.channel_name, cfg.key);
    CHECK(cfg.hash == 0x18);  // not LongFast's 0x08 (old EQ== clash)
    AesEncrypt aes;
    CHECK(aes.set_key(cfg.key.data(), cfg.key.size()));
    auto data = build_data_text("#WX Tokyo");
    auto packet = build_air_packet(cfg, aes, 0xBBBB0002, 777, true, data);
    CHECK(!packet.empty());
    auto rx = decode_rx_packet(packet.data(), packet.size(), 0xBBBB0002,
                               cfg.hash, &aes, nullptr);
    CHECK(rx.kind == RxKind::kChannel);
    CHECK(rx.is_dm_to_us);
    CHECK(rx.header.from == 0xAAAA0001 && rx.header.id == 777);
    CHECK(rx.header.want_ack());
    CHECK(rx.data.portnum == kPortText);
    CHECK_STR(std::string(rx.data.payload.begin(), rx.data.payload.end()),
              "#WX Tokyo");
    // Other channel hash addressed to us: classified for the
    // NO_CHANNEL NAK policy (dm_rx_policy.hpp), not silently lost.
    auto rx2 = decode_rx_packet(packet.data(), packet.size(), 0xBBBB0002,
                                0x12, &aes, nullptr);
    CHECK(rx2.kind == RxKind::kOtherChannel && rx2.is_dm_to_us);
    // NodeInfo with public key round-trip.
    uint8_t key[32];
    for (int i = 0; i < 32; ++i) key[i] = static_cast<uint8_t>(i);
    auto ni = build_data_nodeinfo_with_key("!aaaa0001", "Long", "Shrt",
                                           81, key, 32);
    auto parsed = parse_data(ni.data(), ni.size());
    CHECK(parsed && parsed->portnum == kPortNodeInfo);
    auto info = parse_nodeinfo(parsed->payload.data(),
                               parsed->payload.size());
    CHECK(info && info->public_key.size() == 32);
    CHECK(info && info->public_key[31] == 31);
    CHECK(info && info->role == 0);  // CLIENT, explicit
    CHECK(info && info->has_is_unmessagable && !info->is_unmessagable);
    CHECK(parsed && parsed->bitfield == 1);  // broadcast form
    CHECK_STR(info->long_name, "Long");
    // Routing ACK round-trip.
    auto ack = build_data_routing_ack(777);
    auto ackd = parse_data(ack.data(), ack.size());
    CHECK(ackd && ackd->portnum == kPortRouting);
    CHECK(ackd && ackd->request_id == 777);
    auto err = parse_routing_error(ackd->payload.data(),
                                   ackd->payload.size());
    CHECK(err && *err == 0);
    // ACK wire form: Routing{error_reason field 3 = 0} = 18 00.
    CHECK(ackd && ackd->payload.size() == 2 &&
          ackd->payload[0] == 0x18 && ackd->payload[1] == 0x00);
    // NodeInfo request form.
    auto req = build_data_nodeinfo_request();
    auto reqd = parse_data(req.data(), req.size());
    CHECK(reqd && reqd->portnum == kPortNodeInfo);
    CHECK(reqd && reqd->want_response && reqd->bitfield == 3);
  }

  // ---- mesh RX: Routing ACK on the primary channel ----
  // Stock firmware never PKI-encrypts Routing packets: the ACK
  // for a PKI DM reply arrives channel-encrypted on the peer's
  // primary channel (LongFast/AQ==, hash 0x08), not on JPEQLITE
  // (hash 0x18 since the AQ== key change).  Decoding only the
  // JPEQLITE hash dropped the ACK, pending-ACK never cleared,
  // and the 240 s timeout resent every reply line once (the
  // duplicated #EQ reply, 2026-12-14).  The sketch therefore
  // decodes own channel + primary (mesh_rx.hpp RxChannel).
  {
    using namespace jpeq_send;
    const uint32_t kUs = 0xBBBB0002, kPeer = 0xAAAA0001;
    MeshConfig own;
    own.from_node = kUs;
    own.channel_name = "JPEQLITE";
    expand_psk("AQ==", own.key);
    own.hash = channel_hash(own.channel_name, own.key);
    AesEncrypt own_aes;
    CHECK(own_aes.set_key(own.key.data(), own.key.size()));
    MeshConfig primary;
    primary.from_node = kPeer;
    primary.channel_name = "LongFast";
    expand_psk("AQ==", primary.key);
    primary.hash = channel_hash(primary.channel_name, primary.key);
    AesEncrypt primary_aes;
    CHECK(primary_aes.set_key(primary.key.data(), primary.key.size()));
    CHECK(own.hash == 0x18 && primary.hash == 0x08);
    // Peer ACKs our reply packet 4242 on its primary channel.
    auto ack_packet = build_air_packet(primary, primary_aes, kUs, 9001,
                                       false, build_data_routing_ack(4242));
    CHECK(!ack_packet.empty());
    const RxChannel channels[2] = {{own.hash, &own_aes},
                                   {primary.hash, &primary_aes}};
    auto rx = decode_rx_packet(ack_packet.data(), ack_packet.size(),
                               kUs, channels, 2, nullptr);
    CHECK(rx.kind == RxKind::kChannel);
    CHECK(rx.channel_index == 1);
    CHECK(rx.is_dm_to_us && rx.header.from == kPeer);
    CHECK(rx.data.portnum == kPortRouting);
    CHECK(rx.data.request_id == 4242);
    auto err = parse_routing_error(rx.data.payload.data(),
                                   rx.data.payload.size());
    CHECK(err && *err == 0);
    // Own-channel-only decode (the old sketch behaviour) loses it.
    auto lost = decode_rx_packet(ack_packet.data(), ack_packet.size(),
                                 kUs, own.hash, &own_aes, nullptr);
    CHECK(lost.kind == RxKind::kOtherChannel);
    // Hash collision form (old JPEQLITE+EQ== also 0x08): the
    // first candidate decrypts to garbage, the primary candidate
    // must still be tried and win.
    MeshConfig old_own = own;
    expand_psk("EQ==", old_own.key);
    old_own.hash = channel_hash(old_own.channel_name, old_own.key);
    AesEncrypt old_aes;
    CHECK(old_aes.set_key(old_own.key.data(), old_own.key.size()));
    CHECK(old_own.hash == primary.hash);
    const RxChannel colliding[2] = {{old_own.hash, &old_aes},
                                    {primary.hash, &primary_aes}};
    auto rx2 = decode_rx_packet(ack_packet.data(), ack_packet.size(),
                                kUs, colliding, 2, nullptr);
    CHECK(rx2.kind == RxKind::kChannel);
    CHECK(rx2.channel_index == 1);
    CHECK(rx2.data.portnum == kPortRouting &&
          rx2.data.request_id == 4242);
  }

  // ---- node DB: key lifecycle + throttles ----
  {
    using namespace jpeq_send;
    NodeDb db(0xBBBB0002);
    uint8_t k1[32] = {}, k2[32] = {};
    k1[0] = 1;
    k2[0] = 2;
    CHECK(db.note_key(0xAAAA0001, k1, 32, 1000.0) ==
          NodeDb::KeyResult::kNew);
    CHECK(db.note_key(0xAAAA0001, k1, 32, 1001.0) ==
          NodeDb::KeyResult::kSame);
    CHECK(db.note_key(0xAAAA0001, k2, 32, 1002.0) ==
          NodeDb::KeyResult::kReplaced);
    uint8_t k3[32] = {};
    k3[0] = 3;
    CHECK(db.note_key(0xAAAA0001, k3, 32, 1003.0) ==
          NodeDb::KeyResult::kKeptStale);  // 1/node/hour limit
    CHECK(db.note_key(0xBBBB0002, k1, 32, 1004.0) ==
          NodeDb::KeyResult::kIgnoredOwn);
    CHECK(db.should_request_nodeinfo(0xCCCC0003, 2000.0));
    CHECK(!db.should_request_nodeinfo(0xCCCC0003, 2001.0));
    CHECK(!db.should_request_nodeinfo(0xAAAA0001, 2002.0));  // has key
    std::string text = db.serialize();
    NodeDb back(0xBBBB0002);
    back.deserialize(text, 3000.0);
    auto key = back.key_of(0xAAAA0001);
    CHECK(key && (*key)[0] == 2);
  }

  // ---- pipeline DM enqueue: priority/kind/target, per-target dedup ----
  {
    jpeq_lite_integration::Pipeline pipe(nullptr, nullptr);
    int q = pipe.offer_dm_lines({"[[VOLCANO WR]] No active volcano "
                                 "warnings"},
                                "!aaaa0001", std::nullopt, 1000);
    CHECK(q == 1);
    // Same text to another requester must not be suppressed.
    int q2 = pipe.offer_dm_lines({"[[VOLCANO WR]] No active volcano "
                                  "warnings"},
                                 "!cccc0003", std::nullopt, 1001);
    CHECK(q2 == 1);
    // A resend (routing error, dm_resends=1) of the same text to
    // the same target inside the dedup window must still queue.
    int q3 = pipe.offer_dm_lines(
        {"[[VOLCANO WR]] No active volcano warnings"}, "!aaaa0001",
        std::nullopt, 1002, 1);
    CHECK(q3 == 1);
    auto item = pipe.pop();
    CHECK(item && item->priority == 7);
    CHECK(item && item->kind == SendKind::kDm);
    CHECK(item && item->target == "!aaaa0001");
  }

  // ---- PKI layout: nonce, CCM round-trip, tamper rejection ----
  {
    using namespace jpeq_send;
    uint8_t nonce[13];
    pki_nonce(0x11223344, 0xAABBCCDD, 0x01020304, nonce);
    CHECK(nonce[0] == 0x44 && nonce[3] == 0x11);
    CHECK(nonce[4] == 0xDD && nonce[7] == 0xAA);
    CHECK(nonce[8] == 0x04 && nonce[11] == 0x01 && nonce[12] == 0);
    uint8_t key[32];
    for (int i = 0; i < 32; ++i) key[i] = static_cast<uint8_t>(i * 7);
    AesEncrypt aes;
    CHECK(aes.set_key(key, 32));
    std::string msg = "[[VOLCANO WR]] 2026/12/06 06:40|Sakurajima|Level 3";
    std::vector<uint8_t> cipher;
    CHECK(aes_ccm_encrypt(aes, nonce,
                          reinterpret_cast<const uint8_t*>(msg.data()),
                          msg.size(), cipher));
    CHECK(cipher.size() == msg.size() + 8);
    std::vector<uint8_t> plain;
    CHECK(aes_ccm_decrypt(aes, nonce, cipher.data(), cipher.size(),
                          plain));
    CHECK_STR(std::string(plain.begin(), plain.end()), msg);
    cipher[0] ^= 1;  // tamper
    CHECK(!aes_ccm_decrypt(aes, nonce, cipher.data(), cipher.size(),
                           plain));
    // SHA256 known vector ("abc").
    uint8_t digest[32];
    sha256_32(reinterpret_cast<const uint8_t*>("abc"), 3, digest);
    CHECK(digest[0] == 0xba && digest[1] == 0x78 && digest[31] == 0xad);
  }


  // ---- #msg maintenance relay (2026-12-17) ----
  {
    auto b1 = parseMsgCommand("#msg Maintenance 06:50-07:10.");
    CHECK(b1 && *b1 == "Maintenance 06:50-07:10.");
    auto b2 = parseMsgCommand("#Msg hello");
    CHECK(b2 && *b2 == "hello");
    auto b3 = parseMsgCommand("#MSG  spaced  text ");
    CHECK(b3 && *b3 == "spaced  text");
    CHECK(!parseMsgCommand("#msgx hello"));
    CHECK(!parseMsgCommand("Maintenance 06:50"));
    CHECK(!parseMsgCommand("#EQ"));
    auto b4 = parseMsgCommand("#msg");
    CHECK(b4 && b4->empty());
    // One line, [[JPEQ]] <body> (2026-12-17, YNGMT; Python
    // ensure_custom_prefix form, no date, no [JPEQ] body line).
    auto lines = buildMaintenanceLines("Maintenance 06:50-07:10.");
    CHECK(lines.size() == 1);
    CHECK_STR(lines[0], "[[JPEQ]] Maintenance 06:50-07:10.");
    // A body already carrying a prefix is kept as-is (Python).
    auto kept1 = buildMaintenanceLines("[[JPEQ]] already");
    CHECK(kept1.size() == 1);
    CHECK_STR(kept1[0], "[[JPEQ]] already");
    auto kept2 = buildMaintenanceLines("[TEST] already");
    CHECK(kept2.size() == 1);
    CHECK_STR(kept2[0], "[TEST] already");
    // Unclosed bracket is not a prefix (Python test parity).
    auto unclosed = buildMaintenanceLines("[abc unclosed");
    CHECK(unclosed.size() == 1);
    CHECK_STR(unclosed[0], "[[JPEQ]] [abc unclosed");
    // Default allowlist entry: YN_3 (T1000-E).
    CHECK(msgSenderAllowed(0x1457070d, "!1457070d"));
    CHECK(!msgSenderAllowed(0x1457070e, "!1457070d"));
    CHECK(msgSenderAllowed(0xaabbccdd, "!aabbccdd"));
    CHECK(msgSenderAllowed(0xaabbccdd, "!11223344, !AABBCCDD"));
    CHECK(!msgSenderAllowed(0x11223344, "!aabbccdd"));
    CHECK(!msgSenderAllowed(0xaabbccdd, ""));
    CHECK(!msgSenderAllowed(0, "!00000000"));
  }

  std::printf("dm_test: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}

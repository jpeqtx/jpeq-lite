// send_test.cpp -- host tests for the JPEQLITE send paths
// (LoRa packet construction, MQTT wire encoding, Discord payload,
// SX1262 command encoding, latency ring/format, routing/pacing,
// ASCII display font).  Portable headers only; no Arduino.
//
// Vector provenance:
//   AES: FIPS-197 appendix C (128/256), NIST SP 800-38A F.5.1 CTR.
//   Meshtastic packet: header/Data layout from
//     ~/workspace/spresense-dc-report/meshtastic-wire-spec.md;
//     ciphertext cross-checked with OpenSSL 3.0.13
//     `openssl enc -aes-128-ctr` (key=defaultpsk, IV=nonce) on
//     2026-12-13; channel hashes DCR/AQ== = 0x57 and
//     LongFast/AQ== = 0x08 from the same spec.
//   MQTT/Discord shapes: Python JPEQ (jpeq_tx_yakitama_40.py).
//   SX1262 bytes: SX1261/2 datasheet Rev. 1.2 ch. 11/13 plus the
//     receiver's proven radio parameters.
//
// Build & run: firmware/run_send_test.sh

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "display/adafruit/glcdfont.c"  // vendored Adafruit GFX font
#include "send/discord_payload.hpp"
#include "send/latency.hpp"
#include "send/mesh_packet.hpp"
#include "send/relay.hpp"
#include "send/mqtt_wire.hpp"
#include "send/routing.hpp"
#include "send/sx1262_cmds.hpp"

using namespace jpeq_send;

static int g_pass = 0, g_fail = 0;
#define CHECK(cond)                                                     \
  do {                                                                  \
    if (cond) { ++g_pass; } else {                                      \
      ++g_fail;                                                         \
      std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);       \
    }                                                                   \
  } while (0)

static std::vector<uint8_t> unhex(const char* s) {
  std::vector<uint8_t> out;
  for (size_t i = 0; s[i] && s[i + 1]; i += 2) {
    auto nib = [](char c) {
      if (c >= '0' && c <= '9') return c - '0';
      if (c >= 'a' && c <= 'f') return c - 'a' + 10;
      return c - 'A' + 10;
    };
    out.push_back(static_cast<uint8_t>(nib(s[i]) * 16 + nib(s[i + 1])));
  }
  return out;
}
static bool eq(const std::vector<uint8_t>& a, const char* hex) {
  return a == unhex(hex);
}
static bool eq(const uint8_t* a, size_t n, const char* hex) {
  return std::vector<uint8_t>(a, a + n) == unhex(hex);
}

int main() {
  // ---------------------------------------------------------- AES
  {
    AesEncrypt aes;
    auto key = unhex("000102030405060708090a0b0c0d0e0f");
    CHECK(aes.set_key(key.data(), key.size()));
    auto pt = unhex("00112233445566778899aabbccddeeff");
    uint8_t out[16];
    aes.encrypt_block(pt.data(), out);
    CHECK(eq(out, 16, "69c4e0d86a7b0430d8cdb78070b4c55a"));  // FIPS-197 C.1
  }
  {
    AesEncrypt aes;
    auto key = unhex(
        "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f");
    CHECK(aes.set_key(key.data(), key.size()));
    auto pt = unhex("00112233445566778899aabbccddeeff");
    uint8_t out[16];
    aes.encrypt_block(pt.data(), out);
    CHECK(eq(out, 16, "8ea2b7ca516745bfeafc49904b496089"));  // FIPS-197 C.3
    CHECK(!aes.set_key(key.data(), 24));  // AES-192 not supported
  }
  {
    // NIST SP 800-38A F.5.1 CTR-AES128, first two blocks.
    AesEncrypt aes;
    auto key = unhex("2b7e151628aed2a6abf7158809cf4f3c");
    CHECK(aes.set_key(key.data(), key.size()));
    auto nonce = unhex("f0f1f2f3f4f5f6f7f8f9fafbfcfdfeff");
    auto pt = unhex("6bc1bee22e409f96e93d7e117393172a"
                    "ae2d8a571e03ac9c9eb76fac45af8e51");
    std::vector<uint8_t> out(pt.size());
    aes.ctr_crypt(nonce.data(), pt.data(), out.data(), pt.size());
    CHECK(eq(out, "874d6191b620e3261bef6864990db6ce"
                  "9806f66b7970fdff8617187bb9fffdff"));
  }

  // ------------------------------------------------- PSK expansion
  {
    std::vector<uint8_t> key;
    CHECK(expand_psk("AQ==", key) == PskResult::kOk);
    CHECK(key.size() == 16 && std::memcmp(key.data(), default_psk(), 16) == 0);
    CHECK(expand_psk("EQ==", key) == PskResult::kOk);  // 1-byte index 0x11
    CHECK(key.size() == 16 && key[15] == static_cast<uint8_t>(0x01 + 16));
    CHECK(std::memcmp(key.data(), default_psk(), 15) == 0);
    CHECK(expand_psk("AA==", key) == PskResult::kNoEncryption);
    CHECK(key.empty());
    CHECK(expand_psk("", key) == PskResult::kEmpty);
    CHECK(expand_psk("!!not-base64!!", key) == PskResult::kInvalid);
    // 16-byte and 32-byte raw keys pass through.
    CHECK(expand_psk("AAECAwQFBgcICQoLDA0ODw==", key) == PskResult::kOk);
    CHECK(key.size() == 16 && key[0] == 0 && key[15] == 15);
    CHECK(expand_psk("AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8=",
                     key) == PskResult::kOk);
    CHECK(key.size() == 32 && key[31] == 31);
    // Other lengths: Python pad/truncate to 16.
    CHECK(expand_psk("AQID", key) == PskResult::kPadded);
    CHECK(key.size() == 16 && key[0] == 1 && key[2] == 3 && key[3] == 0);
    // Missing padding is accepted.
    CHECK(expand_psk("AQ", key) == PskResult::kOk);
  }

  // ------------------------------------------- hash / frequency
  {
    std::vector<uint8_t> key;
    expand_psk("AQ==", key);
    CHECK(channel_hash("DCR", key) == 0x57);       // wire spec
    CHECK(channel_hash("LongFast", key) == 0x08);  // wire spec
    // JPEQLITE channel key is AQ== (2026-12-14): xor("JPEQLITE")
    // =0x1A, xor(default key)=0x02 -> 0x18, distinct from LongFast.
    CHECK(channel_hash("JPEQLITE", key) == 0x18);
    CHECK(channel_hash("JPEQLITE", key) !=
          channel_hash("LongFast", key));
    // The old key EQ== collided with LongFast at 0x08; that
    // collision is why the key changed.  No-key form is 0x1A.
    expand_psk("EQ==", key);
    CHECK(channel_hash("JPEQLITE", key) == 0x08);
    CHECK(channel_hash("JPEQLITE", {}) == 0x1A);
    CHECK(djb2("LongFast") == 0x07C63403u);        // wire spec
    CHECK(jp_litefast_freq_hz("") == 923000000u);
    CHECK(jp_litefast_freq_hz("LiteFast") == 923000000u);
    CHECK(jp_litefast_freq_hz("JPEQLITE") == 923000000u);
  }

  // --------------------------------------------- packet construction
  {
    MeshConfig cfg;
    cfg.from_node = 0xa1b2c3d4;
    cfg.channel_name = "JPEQLITE";
    expand_psk("AQ==", cfg.key);  // vector key (OpenSSL cross-check)
    cfg.hash = channel_hash(cfg.channel_name, cfg.key);
    CHECK(cfg.hash == 0x18);
    AesEncrypt aes;
    CHECK(aes.set_key(cfg.key.data(), cfg.key.size()));
    auto data = build_data_text("[EEW] test");
    CHECK(eq(data, "0801120a5b4545575d20746573744801"));
    auto pkt = build_air_packet(cfg, aes, 0xFFFFFFFFu, 0x01020304u,
                                false, data);
    // header: to=ffffffff from=d4c3b2a1 id=04030201 flags=21 hash=18
    //         (hop_limit=1, hop_start=1)
    //         next_hop=00 relay_node=d4 (our low byte, official form)
    // cipher: OpenSSL aes-128-ctr, key=defaultpsk,
    //         iv=0403020100000000d4c3b2a100000000
    CHECK(eq(pkt, "ffffffffd4c3b2a104030201211800d4"
                  "2c86a20bfa3de2f8470ba128f6de959a"));
    // Decrypt round-trip (CTR is symmetric).
    std::vector<uint8_t> back(data.size());
    uint8_t nonce[16] = {0x04, 0x03, 0x02, 0x01, 0, 0, 0, 0,
                         0xd4, 0xc3, 0xb2, 0xa1, 0, 0, 0, 0};
    aes.ctr_crypt(nonce, pkt.data() + 16, back.data(), back.size());
    CHECK(back == data);
    // DM form: destination + want_ack flag bit.
    auto dm = build_air_packet(cfg, aes, 0x11223344u, 7u, true, data);
    CHECK(dm.size() == pkt.size());
    CHECK(dm[0] == 0x44 && dm[3] == 0x11 && dm[12] == 0x29);
    CHECK(dm[14] == 0 && dm[15] == 0xD4);  // next_hop, relay_node=us
    // Low byte 0x00 is carried as 0xFF (getLastByteOfNodeNum).
    CHECK(last_byte_of_node(0x11223300u) == 0xFF);
    CHECK(last_byte_of_node(0x11223344u) == 0x44);
    // Packet IDs: random start, then counter increment, never 0.
    PacketIdCounter ids;
    CHECK(ids.next(0xFFFFFFFEu) == 0xFFFFFFFEu);
    CHECK(ids.next(12345u) == 0xFFFFFFFFu);  // seed ignored after first
    CHECK(ids.next(12345u) == 1u);           // wraps past 0
    CHECK(ids.next(12345u) == 2u);
    PacketIdCounter ids0;
    CHECK(ids0.next(0u) == 1u);
    // Oversize refused, never truncated.
    std::vector<uint8_t> big(240, 'x');
    CHECK(build_air_packet(cfg, aes, 0xFFFFFFFFu, 1u, false, big).empty());
    // Plaintext channel (AA==): Data travels as-is.
    MeshConfig plain = cfg;
    plain.key.clear();
    plain.hash = channel_hash(plain.channel_name, plain.key);
    auto pp = build_air_packet(plain, aes, 0xFFFFFFFFu, 1u, false, data);
    CHECK(std::memcmp(pp.data() + 16, data.data(), data.size()) == 0);
    // NodeInfo Data: portnum 4, User{id,long,short,hw_model=81,
    // role=7 CLIENT explicit 0, is_unmessagable=9 explicit false}.
    auto ni = build_data_nodeinfo("!a1b2c3d4", "JPEQLITE", "JPLT", 81);
    CHECK(ni[0] == 0x08 && ni[1] == 0x04 && ni[2] == 0x12);
    CHECK(ni[ni.size() - 2] == 0x48 && ni[ni.size() - 1] == 0x01);
    bool has_role = false, has_unmessagable = false;
    for (size_t i = 0; i + 1 < ni.size(); ++i) {
      if (ni[i] == 0x38 && ni[i + 1] == 0x00) has_role = true;
      if (ni[i] == 0x48 && ni[i + 1] == 0x00) has_unmessagable = true;
    }
    CHECK(has_role && has_unmessagable);
  }

  // ------------------------------------------------------- envelope
  {
    MeshConfig cfg;
    cfg.from_node = 0xa1b2c3d4;
    cfg.channel_name = "JPEQLITE";
    expand_psk("AQ==", cfg.key);
    cfg.hash = channel_hash(cfg.channel_name, cfg.key);
    uint8_t cipher[4] = {0xDE, 0xAD, 0xBE, 0xEF};
    auto env = build_envelope(cfg, 0xFFFFFFFFu, 0x01020304u, cipher, 4,
                              "!a1b2c3d4");
    // Walk the protobuf fields and verify structure + values.
    auto read_varint = [](const uint8_t* p, size_t n, size_t& at) {
      uint64_t v = 0;
      int shift = 0;
      while (at < n) {
        uint8_t b = p[at++];
        v |= static_cast<uint64_t>(b & 0x7F) << shift;
        if (!(b & 0x80)) break;
        shift += 7;
      }
      return v;
    };
    size_t at = 0;
    CHECK(read_varint(env.data(), env.size(), at) == 0x0A);  // packet
    uint64_t mp_len = read_varint(env.data(), env.size(), at);
    size_t mp_at = at;
    CHECK(mp_at + mp_len < env.size());
    // MeshPacket: from(0x0D fixed32) to(0x15) channel(0x18)
    // encrypted(0x2A) id(0x35) hop_limit(0x48) via_mqtt(0x70)
    // hop_start(0x78).
    CHECK(env[mp_at] == 0x0D && env[mp_at + 5] == 0x15);
    CHECK(env[mp_at + 10] == 0x18 && env[mp_at + 11] == cfg.hash);
    CHECK(env[mp_at + 12] == 0x2A && env[mp_at + 13] == 4);
    CHECK(std::memcmp(env.data() + mp_at + 14, cipher, 4) == 0);
    CHECK(env[mp_at + 18] == 0x35);
    CHECK(env[mp_at + 23] == 0x48 && env[mp_at + 24] == 1);
    CHECK(env[mp_at + 25] == 0x70 && env[mp_at + 26] == 1);
    CHECK(env[mp_at + 27] == 0x78 && env[mp_at + 28] == 1);
    at = mp_at + static_cast<size_t>(mp_len);
    CHECK(env[at] == 0x12);  // channel_id
    CHECK(std::memcmp(env.data() + at + 2, "JPEQLITE", 8) == 0);
    at += 2 + 8;
    CHECK(env[at] == 0x1A);  // gateway_id
    CHECK(std::memcmp(env.data() + at + 2, "!a1b2c3d4", 9) == 0);
    CHECK(at + 2 + 9 == env.size());
    CHECK(node_id_string(0xa1b2c3d4) == "!a1b2c3d4");
    CHECK(parse_node_id("!a1b2c3d4") == 0xa1b2c3d4u);
    CHECK(parse_node_id("A1B2C3D4") == 0xa1b2c3d4u);
    CHECK(parse_node_id("!xyz") == 0);
    CHECK(parse_node_id("") == 0);
    CHECK(parse_node_id("!123456789") == 0);
  }

  // ------------------------------------------------------------ MQTT
  {
    auto conn = mqtt_connect("!a1b2c3d4", "user", "pass", 60);
    // 10 <len> 0004 MQTT 04 C2 003C 0009 !a1b2c3d4 0004 user 0004 pass
    CHECK(eq(conn, "102100044d51545404c2003c00092161316232633364340004"
                   "75736572000470617373"));
    auto anon = mqtt_connect("cid", "", "", 60);
    CHECK(anon[9] == 0x02);  // clean session only, no auth flags
    std::vector<uint8_t> payload(200, 0xAB);
    auto pub = mqtt_publish("msh/JP/2/e/JPEQLITE/!a1b2c3d4",
                            payload.data(), payload.size());
    CHECK(pub[0] == 0x30);
    // remaining length = 2+29+200 = 231 -> varint E7 01
    CHECK(pub[1] == 0xE7 && pub[2] == 0x01);
    CHECK(pub.size() == 3 + 2 + 29 + 200);
    CHECK(pub[3] == 0 && pub[4] == 29);
    CHECK(std::memcmp(pub.data() + 5, "msh/JP/2/e/JPEQLITE/!a1b2c3d4",
                      29) == 0);
    CHECK(eq(mqtt_pingreq(), "c000"));
    CHECK(eq(mqtt_disconnect(), "e000"));
    const uint8_t ok[4] = {0x20, 0x02, 0x00, 0x00};
    const uint8_t bad[4] = {0x20, 0x02, 0x00, 0x05};
    CHECK(mqtt_connack_rc(ok, 4) == 0);
    CHECK(mqtt_connack_rc(bad, 4) == 5);
    CHECK(mqtt_connack_rc(ok, 3) == -1);
    CHECK(mqtt_topic("msh/JP/", "JPEQLITE", "!a1b2c3d4") ==
          "msh/JP/2/e/JPEQLITE/!a1b2c3d4");
  }

  // --------------------------------------------------------- Discord
  {
    CHECK(discord_body("[EEW] test") == "{\"content\": \"[EEW] test\"}");
    CHECK(discord_body("a\"b\\c\nd") ==
          "{\"content\": \"a\\\"b\\\\c\\nd\"}");
    CHECK(json_escape("\x01\x1f") == "\\u0001\\u001f");
    // UTF-8 passes through (Discord renders it identically).
    CHECK(discord_body("\xe7\x81\xbd") == "{\"content\": \"\xe7\x81\xbd\"}");
    auto one = discord_split(std::string(200, 'x'));
    CHECK(one.size() == 1 && one[0].size() == 200);
    std::string long_text(1900, 'a');
    long_text += "\n";
    long_text += std::string(200, 'b');
    auto parts = discord_split(long_text);
    CHECK(parts.size() == 2 && parts[0].size() == 1900 &&
          parts[1].size() == 200);
    auto hard = discord_split(std::string(4000, 'c'));
    CHECK(hard.size() == 3 && hard[0].size() == 1950 &&
          hard[2].size() == 100);
    auto u = parse_webhook_url(
        "https://discord.com/api/webhooks/123456789/abcdef-token");
    CHECK(u.ok && u.tls && u.host == "discord.com" && u.port == 443);
    CHECK(u.path == "/api/webhooks/123456789/abcdef-token");
    auto u2 = parse_webhook_url("http://127.0.0.1:8080/hook");
    CHECK(u2.ok && !u2.tls && u2.port == 8080 && u2.path == "/hook");
    CHECK(!parse_webhook_url("discord.com/hook").ok);
    CHECK(!parse_webhook_url("").ok);
    std::string head = discord_http_head(u, 42);
    CHECK(head.rfind("POST /api/webhooks/123456789/abcdef-token "
                     "HTTP/1.1\r\n", 0) == 0);
    CHECK(head.find("Host: discord.com\r\n") != std::string::npos);
    CHECK(head.find("Content-Type: application/json\r\n") !=
          std::string::npos);
    CHECK(head.find("Content-Length: 42\r\n") != std::string::npos);
    CHECK(http_status_code("HTTP/1.1 204 No Content\r\n") == 204);
    CHECK(http_status_code("HTTP/1.1 429 Too Many Requests\r\n") == 429);
    CHECK(http_status_code("garbage") == -1);
  }

  // ---------------------------------------------------------- SX1262
  {
    Sx1262Params p;
    CmdBuf b;
    CHECK(cmd_set_standby(b, false) == 2 && eq(b.data(), 2, "8000"));
    CHECK(cmd_set_packet_type_lora(b) == 2 && eq(b.data(), 2, "8a01"));
    CHECK(rf_freq_reg(923375000u) == 0x39B60000u);
    CHECK(p.freq_hz == 923000000u && p.sf == 9 && p.bw_hz == 125000 &&
          p.cr == 1 && p.power_dbm == 10);
    CHECK(cmd_set_rf_frequency(b, p.freq_hz) == 5);
    CHECK(cmd_set_pa_config(b) == 5 && eq(b.data(), 5, "9502020001"));
    CHECK(cmd_set_tx_params(b, p.power_dbm) == 3 && eq(b.data(), 3, "8e0a04"));
    CHECK(cmd_set_modulation_params(b, p) == 5 &&
          eq(b.data(), 5, "8b09040100"));  // SF9 BW125 CR4/5 LDRO off
    CHECK(cmd_set_packet_params(b, p, 221) == 7 &&
          eq(b.data(), 7, "8c001000dd0100"));  // preamble16 len221 crc
    CHECK(cmd_set_cad_params(b, 11) == 8 &&
          eq(b.data(), 8, "8803180a00000000"));
    CHECK(cmd_set_dio3_tcxo(b, 0x02) == 5 &&
          eq(b.data(), 5, "9702000140"));
    CHECK(cmd_calibrate(b) == 2 && eq(b.data(), 2, "897f"));
    CHECK(cmd_calibrate_image_jp(b) == 3 && eq(b.data(), 3, "98e1e9"));
    CHECK(cmd_set_tx(b) == 4 && eq(b.data(), 4, "83000000"));
    CHECK(cmd_clear_irq(b) == 3 && eq(b.data(), 3, "0203ff"));
    CHECK(sync_word_reg(0x2B) == 0x24B4);
    CHECK(sync_word_reg(0x12) == 0x1424);
    CHECK(sync_word_reg(0x34) == 0x3444);
    CHECK(ocp_reg_value(140.0f) == 56);
    double air = airtime_ms(p, 221);
    CHECK(air > 1100.0 && air < 1200.0);  // ~1.14 s at SF9/BW125
    CHECK(airtime_ms(p, 32) < airtime_ms(p, 221));
  }

  // --------------------------------------------------------- latency
  {
    LatencyRecord r;
    r.seq = 3;
    r.kind = LatencyKind::kEew;
    r.t0 = 1000000;
    r.t1 = 1000812;
    r.t2 = 1000812;
    r.tq = 1000812;
    r.t3 = 1005022;
    r.t4 = 1040142;
    r.t5 = 2951142;
    r.cad_us = 33000;
    r.packet_id = 0x0a1b2c3d;
    std::string line = format_latency(r);
    CHECK(line == "LAT seq=3 kind=EEW t0_t1_us=812 t1_t2_us=0 "
                  "t2_tq_us=0 tq_t3_us=4210 t3_t4_us=35120 "
                  "cad_us=33000 t0_t4_us=40142 t0_t4_nocad_us=7142 "
                  "t4_t5_us=1911000 id=0a1b2c3d");
    LatencyRecord empty;
    CHECK(format_latency(empty).find("t0_t4_us=-1") != std::string::npos);
    LatencyRing<4> ring;
    for (uint32_t i = 1; i <= 6; ++i) {
      LatencyRecord x;
      x.seq = i;
      ring.push(x);
    }
    CHECK(ring.size() == 4);
    CHECK(ring.at(0).seq == 3 && ring.at(3).seq == 6);
  }

  // ------------------------------------------------ routing / pacing
  {
    CHECK(route_for(0, false).discord);    // jalert
    CHECK(route_for(1, false).discord);    // urgent
    CHECK(route_for(2, false).discord);    // normal
    CHECK(route_for(3, false).discord);    // memorial + Discord copy
    CHECK(!route_for(4, true).discord);    // dm
    CHECK(route_for(2, true).lora && route_for(2, true).mqtt &&
          !route_for(2, true).discord);    // target set => DM form
    // Python worker totals: urgent 15 s, normal 24 s, DM/memorial
    // 12.1 s after the last chunk; split gap 5 s (memorial 3 s).
    // Defaults 8000/3000 (2026-12-14, under 12 s, no-drop evidence);
    // Python form 24000/15000 restorable via config values.
    CHECK(pacing_ms(1) == 3000 && pacing_ms(0) == 3000 &&
          pacing_ms(2) == 8000 && pacing_ms(4) == 8000 &&
          pacing_ms(3) == 8000);
    CHECK(pacing_ms(1, true, 24000, 15000) == 15000 &&
          pacing_ms(2, true, 24000, 15000) == 24000);
    // BW codes are non-linear (0x08 would be 10.4 kHz and CAD/TX
    // would never finish at SF11; found on device 2026-12-14).
    CHECK(bw_code(125000) == 0x04 && bw_code(250000) == 0x05 &&
          bw_code(500000) == 0x06);
    CHECK(pacing_ms(2, false) == 5000 && pacing_ms(1, false) == 5000 &&
          pacing_ms(3, false) == 3000);
    // 0.2.19: interval/split bind non-emergency only.  An
    // interrupt chunk leaves only the urgent tail even as a
    // non-final split chunk; non-emergency keeps split gap
    // then normal interval; config values still apply.
    CHECK(pacing_after_chunk(true, 2, false) == 3000);
    CHECK(pacing_after_chunk(true, 2, true) == 3000);
    CHECK(pacing_after_chunk(false, 2, false) == 5000);
    CHECK(pacing_after_chunk(false, 2, true) == 8000);
    CHECK(pacing_after_chunk(false, 3, false) == 3000);
    CHECK(pacing_after_chunk(true, 2, true, 24000, 15000) == 15000);
    CHECK(pacing_after_chunk(false, 2, true, 24000, 15000) == 24000);
    // EEW preempts pacing; normal waits; FIFO within priority.
    HeldChunk held[3] = {{5, 1}, {3, 2}, {2, 3, true}};
    CHECK(pick_next(held, 3, 1000, 13000) == 2);   // urgent now
    CHECK(pick_next(held, 2, 1000, 13000) == -1);  // pacing holds
    CHECK(pick_next(held, 2, 13000, 13000) == 1);  // tsunami rank 3 before weather 5
    HeldChunk jalert[2] = {{2, 5, true}, {1, 6, true}};
    CHECK(pick_next(jalert, 2, 0, 999999) == 1);   // J-ALERT first
    CHECK(pick_next(held, 0, 0, 0) == -1);
  }

  // ---------------------------------------------------- relay
  {
    using D = RelayDecision;
    const uint32_t kUs = 0x11223344;
    auto mk = [](uint32_t to, uint32_t from, uint32_t id, int hop,
                 int hop_start, bool want_ack, bool via_mqtt,
                 uint8_t hash, uint8_t next_hop, uint8_t relay_node) {
      std::vector<uint8_t> p(20, 0xAB);
      auto put32 = [&p](size_t at, uint32_t v) {
        for (int i = 0; i < 4; ++i)
          p[at + i] = static_cast<uint8_t>((v >> (8 * i)) & 0xFF);
      };
      put32(0, to); put32(4, from); put32(8, id);
      p[12] = static_cast<uint8_t>((hop & 7) | (want_ack ? 0x08 : 0) |
                                   (via_mqtt ? 0x10 : 0) |
                                   ((hop_start & 7) << 5));
      p[13] = hash; p[14] = next_hop; p[15] = relay_node;
      return p;
    };
    RelayEngine e;
    e.set_our_node(kUs);
    CHECK(e.enabled());  // parity default: ordinary node relays
    // Broadcast channel packet: queued, hop 3->2, hop_start and
    // payload preserved, relay_node = our low byte.
    auto p1 = mk(0xFFFFFFFFu, 0xAABBCCDD, 100, 3, 3, false, false,
                 0x57, 0, 0);
    CHECK(e.on_rx(p1.data(), p1.size(), -40, 0, 1000) == D::kQueued);
    CHECK(e.queue_size() == 1);
    // Duplicate while queued: implicit ACK cancels ours.
    CHECK(e.on_rx(p1.data(), p1.size(), -40, 0, 1100) ==
          D::kCancelledOurs);
    CHECK(e.queue_size() == 0);
    CHECK(e.counters().cancelled == 1);
    // Third copy: plain duplicate.
    CHECK(e.on_rx(p1.data(), p1.size(), -40, 0, 1200) ==
          D::kDuplicate);
    // DM to another node (PKI-shaped, hash 0): relayed opaque.
    auto p2 = mk(0x99887766, 0xAABBCCDD, 101, 2, 3, true, false,
                 0, 0, 0xDD);
    CHECK(e.on_rx(p2.data(), p2.size(), 0, 0, 2000) == D::kQueued);
    std::vector<uint8_t> out;
    uint32_t from = 0, id = 0;
    // Contention delay at SNR 0 dB is 1050 ms: not due yet.
    CHECK(!e.pop_due(2000, out, from, id));
    CHECK(e.pop_due(2000 + 1050, out, from, id));
    CHECK(from == 0xAABBCCDD && id == 101);
    CHECK((out[12] & 0x07) == 1);          // hop decremented
    CHECK(((out[12] >> 5) & 0x07) == 3);   // hop_start preserved
    CHECK(out[12] & 0x08);                 // want_ack preserved
    CHECK(out[13] == 0);                   // channel hash preserved
    CHECK(out[15] == 0x44);                // relay_node = our low
    CHECK(std::memcmp(out.data() + 16, p2.data() + 16, 4) == 0);
    e.note_tx_result(true);
    CHECK(e.counters().tx_ok == 1);
    // Own packet, DM to us, hop exhausted, next_hop elsewhere.
    auto own = mk(0xFFFFFFFFu, kUs, 102, 3, 3, false, false, 0x57, 0, 0);
    CHECK(e.on_rx(own.data(), own.size(), 0, 0, 3000) == D::kOwn);
    auto dm = mk(kUs, 0xAABBCCDD, 103, 3, 3, true, false, 0, 0, 0);
    CHECK(e.on_rx(dm.data(), dm.size(), 0, 0, 3000) == D::kDmToUs);
    auto dead = mk(0xFFFFFFFFu, 0xAABBCCDD, 104, 0, 3, false, false,
                   0x57, 0, 0);
    CHECK(e.on_rx(dead.data(), dead.size(), 0, 0, 3000) ==
          D::kHopExhausted);
    auto directed = mk(0x99887766, 0xAABBCCDD, 105, 2, 3, false,
                       false, 0, 0x99, 0);
    CHECK(e.on_rx(directed.data(), directed.size(), 0, 0, 3000) ==
          D::kNextHopOther);
    // next_hop == our low byte: chosen relay, next_hop cleared.
    auto chosen = mk(0x99887766, 0xAABBCCDD, 106, 2, 3, false, false,
                     0, 0x44, 0);
    CHECK(e.on_rx(chosen.data(), chosen.size(), -80, 0, 3000) ==
          D::kQueued);
    CHECK(e.pop_due(3000 + 250, out, from, id));  // -20 dB: 250 ms
    CHECK(out[14] == 0 && out[15] == 0x44);
    // Malformed: short, zero sender.
    CHECK(e.on_rx(p1.data(), 15, 0, 0, 4000) == D::kMalformed);
    auto zero = mk(0xFFFFFFFFu, 0, 107, 3, 3, false, false, 0x57, 0, 0);
    CHECK(e.on_rx(zero.data(), zero.size(), 0, 0, 4000) ==
          D::kMalformed);
    // via_mqtt copy heard on LoRa still relays (gateway downlink
    // must reach the mesh); flag preserved.
    auto mqtt = mk(0xFFFFFFFFu, 0xAABBCCDD, 108, 3, 3, false, true,
                   0x57, 0, 0);
    CHECK(e.on_rx(mqtt.data(), mqtt.size(), -80, 0, 5000) ==
          D::kQueued);
    CHECK(e.pop_due(5250, out, from, id));
    CHECK(out[12] & 0x10);
    // Disabled toggle: nothing queued, pending dropped.
    auto p3 = mk(0xFFFFFFFFu, 0xAABBCCDD, 109, 3, 3, false, false,
                 0x57, 0, 0);
    CHECK(e.on_rx(p3.data(), p3.size(), -80, 0, 6000) == D::kQueued);
    e.set_enabled(false);
    CHECK(e.queue_size() == 0);
    auto p4 = mk(0xFFFFFFFFu, 0xAABBCCDD, 110, 3, 3, false, false,
                 0x57, 0, 0);
    CHECK(e.on_rx(p4.data(), p4.size(), -80, 0, 6100) ==
          D::kDisabled);
    e.set_enabled(true);
    // Seen TTL expiry: same (from,id) after TTL is a new packet.
    RelayEngine ttl(16, 4, 1000, 60000);
    ttl.set_our_node(kUs);
    CHECK(ttl.on_rx(p1.data(), p1.size(), -80, 0, 0) == D::kQueued);
    CHECK(ttl.pop_due(250, out, from, id));
    CHECK(ttl.on_rx(p1.data(), p1.size(), -80, 0, 2000) ==
          D::kQueued);
    // Queue bound + stale drop.
    RelayEngine small(16, 1, 600000, 1000);
    small.set_our_node(kUs);
    CHECK(small.on_rx(p1.data(), p1.size(), 40, 0, 0) == D::kQueued);
    CHECK(small.on_rx(p4.data(), p4.size(), 40, 0, 0) ==
          D::kQueueFull);
    CHECK(!small.pop_due(2000, out, from, id));  // stale dropped
    CHECK(small.counters().stale_dropped == 1);
    CHECK(small.queue_size() == 0);
    // Contention delay grows with SNR, jitter bounded.
    CHECK(RelayEngine::contention_delay_ms(-80, 0) == 250);
    CHECK(RelayEngine::contention_delay_ms(40, 0) == 1450);
    CHECK(RelayEngine::contention_delay_ms(-40, 999) ==
          650 + 249);
    CHECK(RelayEngine::contention_delay_ms(-80, 0) <
          RelayEngine::contention_delay_ms(0, 0));
    // Earliest-due first.
    RelayEngine order;
    order.set_our_node(kUs);
    auto slow = mk(0xFFFFFFFFu, 0x11111111, 200, 3, 3, false, false,
                   0x57, 0, 0);
    auto fast = mk(0xFFFFFFFFu, 0x22222222, 201, 3, 3, false, false,
                   0x57, 0, 0);
    CHECK(order.on_rx(slow.data(), slow.size(), 40, 0, 0) ==
          D::kQueued);
    CHECK(order.on_rx(fast.data(), fast.size(), -80, 0, 0) ==
          D::kQueued);
    CHECK(order.next_due_ms() == 250);
    CHECK(order.pop_due(2000, out, from, id) && id == 201);
    CHECK(order.pop_due(2000, out, from, id) && id == 200);
  }

  // ---------------------------------------------------- display font
  {
    // Vendored Adafruit glcdfont must match the device-verified
    // Msp2807Test.ino FONT table exactly for every glyph that
    // sketch proved on real hardware (A-Z, 0-9, space, . : - /).
    // The previous home-grown table differed in 18 of these 41
    // glyphs and garbled on the panel (2026-12-13 photo); this
    // check exists so that cannot ship again.
    static const uint8_t kVerified[][5] = {
        {0x7C,0x12,0x11,0x12,0x7C},{0x7F,0x49,0x49,0x49,0x36},  // A B
        {0x3E,0x41,0x41,0x41,0x22},{0x7F,0x41,0x41,0x41,0x3E},  // C D
        {0x7F,0x49,0x49,0x49,0x41},{0x7F,0x09,0x09,0x09,0x01},  // E F
        {0x3E,0x41,0x41,0x51,0x73},{0x7F,0x08,0x08,0x08,0x7F},  // G H
        {0x00,0x41,0x7F,0x41,0x00},{0x20,0x40,0x41,0x3F,0x01},  // I J
        {0x7F,0x08,0x14,0x22,0x41},{0x7F,0x40,0x40,0x40,0x40},  // K L
        {0x7F,0x02,0x1C,0x02,0x7F},{0x7F,0x04,0x08,0x10,0x7F},  // M N
        {0x3E,0x41,0x41,0x41,0x3E},{0x7F,0x09,0x09,0x09,0x06},  // O P
        {0x3E,0x41,0x51,0x21,0x5E},{0x7F,0x09,0x19,0x29,0x46},  // Q R
        {0x26,0x49,0x49,0x49,0x32},{0x03,0x01,0x7F,0x01,0x03},  // S T
        {0x3F,0x40,0x40,0x40,0x3F},{0x1F,0x20,0x40,0x20,0x1F},  // U V
        {0x3F,0x40,0x38,0x40,0x3F},{0x63,0x14,0x08,0x14,0x63},  // W X
        {0x03,0x04,0x78,0x04,0x03},{0x61,0x59,0x49,0x4D,0x43},  // Y Z
        {0x3E,0x51,0x49,0x45,0x3E},{0x00,0x42,0x7F,0x40,0x00},  // 0 1
        {0x72,0x49,0x49,0x49,0x46},{0x21,0x41,0x49,0x4D,0x33},  // 2 3
        {0x18,0x14,0x12,0x7F,0x10},{0x27,0x45,0x45,0x45,0x39},  // 4 5
        {0x3C,0x4A,0x49,0x49,0x31},{0x41,0x21,0x11,0x09,0x07},  // 6 7
        {0x36,0x49,0x49,0x49,0x36},{0x46,0x49,0x49,0x29,0x1E},  // 8 9
        {0x00,0x00,0x00,0x00,0x00},{0x00,0x00,0x60,0x60,0x00},  // sp .
        {0x00,0x00,0x14,0x00,0x00},{0x08,0x08,0x08,0x08,0x08},  // : -
        {0x20,0x10,0x08,0x04,0x02},                             // /
    };
    static const char kChars[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                                 "0123456789 .: -/";
    const char punct[5] = {' ', '.', ':', '-', '/'};
    bool ok = true;
    for (int i = 0; i < 36; ++i) {
      const unsigned char* g = &font[(uint8_t)kChars[i] * 5];
      if (std::memcmp(g, kVerified[i], 5) != 0) ok = false;
    }
    for (int i = 0; i < 5; ++i) {
      char c = punct[i];
      const unsigned char* g = &font[(uint8_t)c * 5];
      if (std::memcmp(g, kVerified[36 + i], 5) != 0) ok = false;
    }
    CHECK(ok);  // all 41 device-verified glyphs byte-identical
    bool any_blank = false;
    for (int c = '!'; c <= '~'; ++c) {
      const unsigned char* g = &font[c * 5];
      if (!(g[0] | g[1] | g[2] | g[3] | g[4])) any_blank = true;
    }
    CHECK(!any_blank);  // every printable char draws something
  }

  // Discord/MQTT copy urgency and eviction (0.2.18): priority
  // 1 J/L-ALERT, 2 EEW, 3 tsunami are urgent; 4+ are not.  An
  // urgent copy evicts the oldest non-urgent copy, and only an
  // all-urgent queue loses its oldest urgent copy.
  CHECK(discord_urgent_for_priority(1));
  CHECK(discord_urgent_for_priority(2));
  CHECK(discord_urgent_for_priority(3));
  CHECK(!discord_urgent_for_priority(4));
  CHECK(!discord_urgent_for_priority(8));
  {
    const int mixed[] = {5, 2, 7, 3};
    CHECK(evict_index_for_urgent(mixed, 4) == 0);
    const int urgent_first[] = {1, 2, 6, 3};
    CHECK(evict_index_for_urgent(urgent_first, 4) == 2);
    const int all_urgent[] = {3, 1, 2};
    CHECK(evict_index_for_urgent(all_urgent, 3) == 0);
    CHECK(evict_index_for_urgent(all_urgent, 0) == -1);
  }
  // EEW-active deadline: active inside the 30 s window, inactive
  // at/after it, inactive when unset, and wrap-safe.
  CHECK(kEewActiveWindowMs == 30000);
  CHECK(deadline_active(1000, deadline_from(1000, 30000)));
  CHECK(deadline_active(30999, deadline_from(1000, 30000)));
  CHECK(!deadline_active(31000, deadline_from(1000, 30000)));
  CHECK(!deadline_active(1000, 0));
  CHECK(deadline_from(0xFFFFFFF0u, 30000) != 0);
  CHECK(deadline_active(0xFFFFFFF0u,
                        deadline_from(0xFFFFFFF0u, 30000)));
  CHECK(!deadline_active(40000,
                         deadline_from(0xFFFFFFF0u, 30000)));
  // Tsunami interrupt pacing: a priority-3 interrupt chunk
  // preempts pacing, but J/L-ALERT (1) and EEW (2) interrupts
  // still go first; a non-interrupt priority-3 chunk waits.
  {
    const HeldChunk held[] = {{5, 1, false}, {3, 2, true}};
    CHECK(pick_next(held, 2, 1000, 999999) == 1);
    const HeldChunk order[] = {{3, 1, true}, {2, 2, true},
                               {1, 3, true}};
    CHECK(pick_next(order, 3, 1000, 999999) == 2);
    const HeldChunk order2[] = {{3, 1, true}, {2, 2, true}};
    CHECK(pick_next(order2, 2, 1000, 999999) == 1);
    const HeldChunk waiting[] = {{3, 1, false}};
    CHECK(pick_next(waiting, 1, 1000, 999999) == -1);
    CHECK(pick_next(waiting, 1, 999999, 999999) == 0);
  }
  // Relay/direct hold follows urgent_held, which the sketch
  // derives from interrupt chunks: tsunami now holds relay too.
  CHECK(!relay_may_transmit(true));
  CHECK(relay_may_transmit(false));
  std::printf("send_test: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail == 0 ? 0 : 1;
}

#pragma once
// pki.hpp -- Meshtastic PKI DM encryption (X25519 + AES-256-CCM).
//
// Wire format (Meshtastic firmware CryptoEngine::encryptCurve25519,
// verified against firmware-derived protocol notes 2026-12-13):
//   header channel hash = 0, to = destination node (never broadcast)
//   shared = X25519(our_private, their_public)
//   key    = SHA256(shared)                       (AES-256)
//   extra  = random u32
//   nonce  = [packet_id LE32][extra LE32][from LE32][0x00]  (13 B)
//   CCM tag M = 8 bytes, L = 2, no AAD
//   payload = ciphertext || tag(8) || extra(LE32)   (12 B overhead)
// The sender public key is NOT carried in the packet: the receiver
// must already hold it from NodeInfo (User.public_key field 8),
// which is why NodeInfo broadcast/request handling matters.
//
// CCM + nonce + packet layout are portable and host-tested.
// X25519 + key persistence use mbedTLS/LittleFS on device; on host
// they are stubs returning failure (crypto path then plain-DM).

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <vector>

#include "mesh_packet.hpp"
#include "mesh_rx.hpp"

#include "../vendor/jpeqlite/sha256.hpp"
#ifdef ARDUINO
#include <LittleFS.h>
#include <esp_random.h>
#include <psa/crypto.h>
#endif

namespace jpeq_send {

inline constexpr size_t kPkiOverhead = 12;  // tag 8 + extraNonce 4

inline void pki_nonce(uint32_t packet_id, uint32_t extra_nonce,
                      uint32_t from_node, uint8_t nonce13[13]) {
  auto put32 = [&](size_t at, uint32_t v) {
    for (int i = 0; i < 4; ++i)
      nonce13[at + i] = static_cast<uint8_t>((v >> (8 * i)) & 0xFF);
  };
  put32(0, packet_id);
  put32(4, extra_nonce);
  put32(8, from_node);
  nonce13[12] = 0;
}

// AES-CCM (RFC 3610) with M=8, L=2, no AAD, over AesEncrypt.
// encrypt: out = ciphertext || tag(8).  decrypt verifies the tag.
inline bool aes_ccm_encrypt(AesEncrypt& aes, const uint8_t nonce13[13],
                            const uint8_t* plain, size_t len,
                            std::vector<uint8_t>& out) {
  if (len > 0xFFFF) return false;
  uint8_t b0[16] = {};
  b0[0] = static_cast<uint8_t>(((8 - 2) / 2) << 3 | (2 - 1));  // 0x19
  std::memcpy(b0 + 1, nonce13, 13);
  b0[14] = static_cast<uint8_t>(len >> 8);
  b0[15] = static_cast<uint8_t>(len & 0xFF);
  uint8_t mac[16];
  aes.encrypt_block(b0, mac);
  for (size_t i = 0; i < len; i += 16) {
    uint8_t block[16] = {};
    size_t take = len - i < 16 ? len - i : 16;
    std::memcpy(block, plain + i, take);
    for (int j = 0; j < 16; ++j) block[j] ^= mac[j];
    aes.encrypt_block(block, mac);
  }
  // CTR encryption starting at counter 1; tag masked with counter 0.
  out.assign(len + 8, 0);
  uint8_t ctr[16] = {};
  ctr[0] = 2 - 1;  // L-1
  std::memcpy(ctr + 1, nonce13, 13);
  auto crypt = [&](size_t offset, const uint8_t* in, uint8_t* dst,
                   size_t n) {
    size_t done = 0;
    while (done < n) {
      uint32_t counter = static_cast<uint32_t>((offset + done) / 16);
      ctr[14] = static_cast<uint8_t>(counter >> 8);
      ctr[15] = static_cast<uint8_t>(counter & 0xFF);
      uint8_t stream[16];
      aes.encrypt_block(ctr, stream);
      size_t block_at = (offset + done) % 16;
      size_t take = 16 - block_at;
      if (take > n - done) take = n - done;
      for (size_t j = 0; j < take; ++j)
        dst[done + j] = static_cast<uint8_t>(in[done + j] ^ stream[block_at + j]);
      done += take;
    }
  };
  crypt(16, plain, out.data(), len);  // counter 1..
  uint8_t tag_mask[16];
  ctr[14] = 0;
  ctr[15] = 0;
  aes.encrypt_block(ctr, tag_mask);
  for (int j = 0; j < 8; ++j)
    out[len + j] = static_cast<uint8_t>(mac[j] ^ tag_mask[j]);
  return true;
}

inline bool aes_ccm_decrypt(AesEncrypt& aes, const uint8_t nonce13[13],
                            const uint8_t* cipher_tag, size_t len,
                            std::vector<uint8_t>& plain_out) {
  if (len < 8) return false;
  size_t plain_len = len - 8;
  std::vector<uint8_t> plain(plain_len);
  uint8_t ctr[16] = {};
  ctr[0] = 2 - 1;
  std::memcpy(ctr + 1, nonce13, 13);
  size_t done = 0;
  while (done < plain_len) {
    uint32_t counter = 1 + static_cast<uint32_t>(done / 16);
    ctr[14] = static_cast<uint8_t>(counter >> 8);
    ctr[15] = static_cast<uint8_t>(counter & 0xFF);
    uint8_t stream[16];
    aes.encrypt_block(ctr, stream);
    size_t take = plain_len - done < 16 ? plain_len - done : 16;
    for (size_t j = 0; j < take; ++j)
      plain[done + j] =
          static_cast<uint8_t>(cipher_tag[done + j] ^ stream[j]);
    done += take;
  }
  // Recompute MAC over plaintext and compare (constant-time-ish).
  std::vector<uint8_t> check;
  if (!aes_ccm_encrypt(aes, nonce13, plain.data(), plain_len, check))
    return false;
  uint8_t diff = 0;
  for (int j = 0; j < 8; ++j)
    diff |= static_cast<uint8_t>(check[plain_len + j] ^
                                 cipher_tag[plain_len + j]);
  if (diff != 0) return false;
  plain_out = plain;
  return true;
}

inline void sha256_32(const uint8_t* data, size_t len, uint8_t out[32]) {
  jpeqlite::Sha256 h;
  h.update(data, len);
  h.finish(out);
}

// ---- device keypair + X25519 (mbedTLS) -------------------------------
struct PkiKeys {
  std::array<uint8_t, 32> private_key{};
  std::array<uint8_t, 32> public_key{};
  bool ready = false;
};
inline PkiKeys& pki_keys() {
  static PkiKeys keys;
  return keys;
}
inline const uint8_t* pki_public_key() {
  return pki_keys().ready ? pki_keys().public_key.data() : nullptr;
}

#ifdef ARDUINO
// X25519 via PSA Crypto (TF-PSA in esp32 core 4.0.0; the legacy
// mbedtls/ecp.h + sha256.h public headers are gone there).
inline bool x25519_shared(const uint8_t private_key[32],
                          const uint8_t public_key[32],
                          uint8_t shared_out[32]) {
  if (psa_crypto_init() != PSA_SUCCESS) return false;
  psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
  psa_set_key_type(&attr,
                   PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_MONTGOMERY));
  psa_set_key_bits(&attr, 255);
  psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_DERIVE);
  psa_set_key_algorithm(&attr, PSA_ALG_ECDH);
  psa_key_id_t key = PSA_KEY_ID_NULL;
  bool ok = psa_import_key(&attr, private_key, 32, &key) == PSA_SUCCESS;
  psa_reset_key_attributes(&attr);
  if (!ok) return false;
  size_t out_len = 0;
  psa_status_t st = psa_raw_key_agreement(
      PSA_ALG_ECDH, key, public_key, 32, shared_out, 32, &out_len);
  psa_destroy_key(key);
  if (st != PSA_SUCCESS || out_len != 32) return false;
  uint8_t any = 0;  // reject small-order peer key (all-zero shared)
  for (int i = 0; i < 32; ++i) any |= shared_out[i];
  return any != 0;
}

inline bool pki_init() {
  PkiKeys& keys = pki_keys();
  if (keys.ready) return true;
  LittleFS.mkdir("/state");
  File f = LittleFS.open("/state/pki_key.bin", "r");
  if (f && f.size() == 64) {
    size_t got = f.read(keys.private_key.data(), 32);
    got += f.read(keys.public_key.data(), 32);
    f.close();
    if (got == 64) {
      keys.ready = true;
      return true;
    }
  }
  if (f) f.close();
  // Generate: random private key, public = X25519(private, base 9).
  esp_fill_random(keys.private_key.data(), 32);
  uint8_t base[32] = {9};
  if (!x25519_shared(keys.private_key.data(), base,
                     keys.public_key.data()))
    return false;
  f = LittleFS.open("/state/pki_key.bin", "w");
  if (f) {
    f.write(keys.private_key.data(), 32);
    f.write(keys.public_key.data(), 32);
    f.close();
  }
  keys.ready = true;
  return true;
}
#else
inline bool x25519_shared(const uint8_t[32], const uint8_t[32],
                          uint8_t[32]) {
  return false;  // host: no X25519; CCM/layout tested separately
}
inline bool pki_init() { return false; }
#endif

// Encrypt Data bytes to a recipient; returns ciphertext||tag||extra.
inline std::vector<uint8_t> pki_encrypt_payload(
    uint32_t from_node, uint32_t packet_id, const std::vector<uint8_t>& data,
    const uint8_t recipient_public_key[32], uint32_t extra_nonce) {
  PkiKeys& keys = pki_keys();
  if (!keys.ready) return {};
  uint8_t shared[32];
  if (!x25519_shared(keys.private_key.data(), recipient_public_key,
                     shared))
    return {};
  uint8_t aes_key[32];
  sha256_32(shared, 32, aes_key);
  AesEncrypt aes;
  if (!aes.set_key(aes_key, 32)) return {};
  uint8_t nonce[13];
  pki_nonce(packet_id, extra_nonce, from_node, nonce);
  std::vector<uint8_t> out;
  if (!aes_ccm_encrypt(aes, nonce, data.data(), data.size(), out))
    return {};
  for (int i = 0; i < 4; ++i)
    out.push_back(static_cast<uint8_t>((extra_nonce >> (8 * i)) & 0xFF));
  return out;
}

// Decrypt a PKI payload from a sender whose public key we hold.
inline std::optional<std::vector<uint8_t>> pki_decrypt(
    const RxHeader& header, const uint8_t* payload, size_t len,
    const uint8_t sender_public_key[32]) {
  PkiKeys& keys = pki_keys();
  if (!keys.ready || len < kPkiOverhead) return std::nullopt;
  uint32_t extra = static_cast<uint32_t>(payload[len - 4]) |
                   (static_cast<uint32_t>(payload[len - 3]) << 8) |
                   (static_cast<uint32_t>(payload[len - 2]) << 16) |
                   (static_cast<uint32_t>(payload[len - 1]) << 24);
  uint8_t shared[32];
  if (!x25519_shared(keys.private_key.data(), sender_public_key, shared))
    return std::nullopt;
  uint8_t aes_key[32];
  sha256_32(shared, 32, aes_key);
  AesEncrypt aes;
  if (!aes.set_key(aes_key, 32)) return std::nullopt;
  uint8_t nonce[13];
  pki_nonce(header.id, extra, header.from, nonce);
  std::vector<uint8_t> plain;
  if (!aes_ccm_decrypt(aes, nonce, payload, len - 4, plain))
    return std::nullopt;
  return plain;
}

// Build the on-air PKI DM packet (channel hash 0, hop = hop_limit
// for both hop_limit and hop_start, same value as channel sends).
inline std::vector<uint8_t> build_pki_air_packet(
    uint32_t from_node, uint32_t to_node, uint32_t packet_id,
    bool want_ack, const std::vector<uint8_t>& data,
    const uint8_t recipient_public_key[32], int hop_limit = 1) {
  uint32_t extra = 0;
#ifdef ARDUINO
  extra = esp_random();
#endif
  auto payload = pki_encrypt_payload(from_node, packet_id, data,
                                     recipient_public_key, extra);
  if (payload.empty() || 16 + payload.size() > 255) return {};
  std::vector<uint8_t> out;
  auto put32 = [&out](uint32_t v) {
    for (int i = 0; i < 4; ++i)
      out.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFF));
  };
  put32(to_node);
  put32(from_node);
  put32(packet_id);
  out.push_back(static_cast<uint8_t>((hop_limit & 0x07) |
                                     ((hop_limit & 0x07) << 5) |
                                     (want_ack ? 0x08 : 0x00)));
  out.push_back(0);  // channel hash 0 = PKI
  out.push_back(0);  // next_hop
  out.push_back(last_byte_of_node(from_node));  // relay_node = us
  out.insert(out.end(), payload.begin(), payload.end());
  return out;
}

}  // namespace jpeq_send

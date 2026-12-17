// OTA manifest signing: HMAC-SHA256 over the raw manifest bytes
// with the signature value zeroed (2026-12-17, YNGMT: signing +
// distribution via the old JPEQ PC).
//
// Form: the manifest JSON carries "signature":"<64 lower hex>".
// The signer (tools/ota-distribution/sign_manifest.py) computes
// HMAC-SHA256(key, bytes with the 64 signature chars replaced by
// '0') and writes the hex into that field.  Verification repeats
// the zeroing on the received bytes, so no JSON canonicalisation
// is needed and any byte change anywhere else breaks the MAC.
// The key (32 bytes, hex) lives only in send_config.h on the
// device (OTA_SIGN_KEY_HEX) and in the signer's key file on the
// old PC; never in this repository.  Empty key = unsigned LAN
// form, exactly the previous behaviour.  HMAC is chosen over
// Ed25519 for implementation safety on device; the trade-off is
// that a extracted device key can forge manifests, acceptable on
// the home LAN distribution form.  Portable C++17.
#pragma once
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "sha256.hpp"

namespace jpeqlite {

inline bool hex_decode(const std::string& hex,
                       std::vector<uint8_t>& out) {
  if (hex.size() % 2 != 0) return false;
  auto nib = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  out.clear();
  out.reserve(hex.size() / 2);
  for (size_t i = 0; i < hex.size(); i += 2) {
    int hi = nib(hex[i]), lo = nib(hex[i + 1]);
    if (hi < 0 || lo < 0) return false;
    out.push_back(static_cast<uint8_t>((hi << 4) | lo));
  }
  return true;
}

inline std::string hmac_sha256_hex(const uint8_t* key, size_t key_len,
                                   const uint8_t* data, size_t len) {
  uint8_t key_block[64] = {};
  if (key_len > 64) {
    Sha256 h;
    h.update(key, key_len);
    h.finish(key_block);
  } else if (key_len > 0) {
    std::memcpy(key_block, key, key_len);
  }
  uint8_t pad[64];
  for (int i = 0; i < 64; ++i) pad[i] = key_block[i] ^ 0x36;
  Sha256 inner;
  inner.update(pad, 64);
  if (len > 0) inner.update(data, len);
  uint8_t inner_digest[32];
  inner.finish(inner_digest);
  for (int i = 0; i < 64; ++i) pad[i] = key_block[i] ^ 0x5c;
  Sha256 outer;
  outer.update(pad, 64);
  outer.update(inner_digest, 32);
  uint8_t digest[32];
  outer.finish(digest);
  static const char* kHex = "0123456789abcdef";
  std::string out;
  out.reserve(64);
  for (uint8_t b : digest) {
    out.push_back(kHex[b >> 4]);
    out.push_back(kHex[b & 0xF]);
  }
  return out;
}

// Locate "signature":"<64 hex>" in raw manifest bytes.  Returns
// the offset of the 64 hex chars, or npos.  Whitespace between
// tokens is allowed; anything else is not a signed manifest.
inline size_t find_signature_value(const std::string& json,
                                   std::string& value_out) {
  const std::string needle = "\"signature\"";
  size_t pos = 0;
  while ((pos = json.find(needle, pos)) != std::string::npos) {
    size_t i = pos + needle.size();
    auto skip_ws = [&]() {
      while (i < json.size() &&
             (json[i] == ' ' || json[i] == '\t' || json[i] == '\n' ||
              json[i] == '\r'))
        ++i;
    };
    skip_ws();
    if (i < json.size() && json[i] == ':') {
      ++i;
      skip_ws();
      if (i < json.size() && json[i] == '"') {
        ++i;
        if (i + 64 < json.size() && json[i + 64] == '"' &&
            is_lower_hex(json.substr(i, 64), 64)) {
          value_out = json.substr(i, 64);
          return i;
        }
      }
    }
    pos += needle.size();
  }
  return std::string::npos;
}

// Verify a signed manifest.  key_hex: 64 hex chars (32 bytes).
// Returns false with a reason in error on any mismatch; the
// caller must refuse the manifest then (fail closed).
inline bool verify_manifest_signature(const std::string& json,
                                      const std::string& key_hex,
                                      std::string& error) {
  std::vector<uint8_t> key;
  if (!is_lower_hex(key_hex, 64) || !hex_decode(key_hex, key)) {
    error = "OTA sign key malformed (want 64 lower hex)";
    return false;
  }
  std::string value;
  size_t at = find_signature_value(json, value);
  if (at == std::string::npos) {
    error = "manifest signature missing/malformed";
    return false;
  }
  std::string zeroed = json;
  for (size_t i = 0; i < 64; ++i) zeroed[at + i] = '0';
  std::string mac = hmac_sha256_hex(
      key.data(), key.size(),
      reinterpret_cast<const uint8_t*>(zeroed.data()), zeroed.size());
  if (!hex_equal_ct(mac, value)) {
    error = "manifest signature mismatch";
    return false;
  }
  return true;
}

}  // namespace jpeqlite

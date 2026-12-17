// Host tests: manifest HMAC signing (manifest_sign.hpp).
#include <cstdio>
#include <string>

#include "jpeqlite/manifest_sign.hpp"

static int failures = 0;
#define CHECK(cond)                                        \
  do {                                                     \
    if (!(cond)) {                                         \
      std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__,   \
                  #cond);                                  \
      ++failures;                                          \
    }                                                      \
  } while (0)

int main() {
  using namespace jpeqlite;
  // RFC 4231 test case 1: key 0x0b x20, data "Hi There".
  {
    std::vector<uint8_t> key(20, 0x0b);
    const char* data = "Hi There";
    CHECK(hmac_sha256_hex(key.data(), key.size(),
                          reinterpret_cast<const uint8_t*>(data),
                          8) ==
          "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7");
  }
  const std::string key_hex(64, 'a');  // test key only
  std::vector<uint8_t> key;
  CHECK(hex_decode(key_hex, key) && key.size() == 32);
  std::string json =
      "{\"schema\":1,\"version\":\"1.2.3\",\"signature\":\"" +
      std::string(64, '0') + "\"}";
  std::string mac = hmac_sha256_hex(
      key.data(), key.size(),
      reinterpret_cast<const uint8_t*>(json.data()), json.size());
  std::string signed_json = json;
  size_t at = signed_json.find(std::string(64, '0'));
  signed_json.replace(at, 64, mac);
  std::string error;
  CHECK(verify_manifest_signature(signed_json, key_hex, error));
  // Tampered body fails.
  std::string tampered = signed_json;
  tampered[tampered.find("1.2.3")] = '9';
  CHECK(!verify_manifest_signature(tampered, key_hex, error));
  // Wrong key fails.
  CHECK(!verify_manifest_signature(signed_json, std::string(64, 'b'),
                                   error));
  // Missing signature fails; malformed key fails.
  CHECK(!verify_manifest_signature("{\"schema\":1}", key_hex, error));
  CHECK(!verify_manifest_signature(signed_json, "xyz", error));
  // Whitespace form still verifies (signer writes compact, but
  // the zeroing rule is byte-based either way).
  std::string spaced =
      "{ \"schema\" : 1, \"signature\" : \"" + std::string(64, '0') +
      "\" }";
  std::string mac2 = hmac_sha256_hex(
      key.data(), key.size(),
      reinterpret_cast<const uint8_t*>(spaced.data()), spaced.size());
  spaced.replace(spaced.find(std::string(64, '0')), 64, mac2);
  CHECK(verify_manifest_signature(spaced, key_hex, error));
  std::printf("manifest_sign: %s\n", failures ? "FAIL" : "ok");
  return failures ? 1 : 0;
}

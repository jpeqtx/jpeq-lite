// Portable SHA-256 (FIPS 180-4). No platform dependencies.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

namespace jpeqlite {

class Sha256 {
 public:
  Sha256() { reset(); }
  void reset();
  void update(const uint8_t* data, size_t len);
  // Writes 32 bytes to out; object must be reset before reuse.
  void finish(uint8_t out[32]);

 private:
  void compress(const uint8_t block[64]);
  uint32_t state_[8];
  uint64_t total_len_ = 0;
  uint8_t buf_[64];
  size_t buf_len_ = 0;
};

std::string sha256_hex(const uint8_t* data, size_t len);
// Constant-time comparison of two equal-length hex strings.
bool hex_equal_ct(const std::string& a, const std::string& b);
bool is_lower_hex(const std::string& s, size_t expected_len);

}  // namespace jpeqlite

#pragma once
// shot_encode.hpp -- TFT screenshot dump encoding (portable, host
// tested).  Frame is RGB565; encoding is run-length pairs
// (uint16 count LE, uint16 pixel LE), base64 for serial transport.
// Wire format on serial:
//   SHOT-BEGIN w=320 h=240 fmt=rgb565-rle bytes=<rle bytes> crc32=<hex>
//   <base64 lines, 76 chars>
//   SHOT-END
// crc32 is over the RLE byte stream.  Host converter:
// firmware/shot_to_png.py.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace jpeq_display {

inline uint32_t shot_crc32(const uint8_t* data, size_t n) {
  uint32_t crc = 0xFFFFFFFFu;
  for (size_t i = 0; i < n; ++i) {
    crc ^= data[i];
    for (int k = 0; k < 8; ++k)
      crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
  }
  return crc ^ 0xFFFFFFFFu;
}

inline std::vector<uint8_t> shot_rle_encode(const uint16_t* px, size_t n) {
  std::vector<uint8_t> out;
  size_t i = 0;
  while (i < n) {
    size_t run = 1;
    while (i + run < n && px[i + run] == px[i] && run < 0xFFFF) ++run;
    out.push_back(static_cast<uint8_t>(run & 0xFF));
    out.push_back(static_cast<uint8_t>(run >> 8));
    out.push_back(static_cast<uint8_t>(px[i] & 0xFF));
    out.push_back(static_cast<uint8_t>(px[i] >> 8));
    i += run;
  }
  return out;
}

inline std::string shot_base64(const uint8_t* data, size_t n) {
  static const char kTab[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve((n + 2) / 3 * 4);
  for (size_t i = 0; i < n; i += 3) {
    uint32_t v = static_cast<uint32_t>(data[i]) << 16;
    if (i + 1 < n) v |= static_cast<uint32_t>(data[i + 1]) << 8;
    if (i + 2 < n) v |= data[i + 2];
    out.push_back(kTab[(v >> 18) & 63]);
    out.push_back(kTab[(v >> 12) & 63]);
    out.push_back(i + 1 < n ? kTab[(v >> 6) & 63] : '=');
    out.push_back(i + 2 < n ? kTab[v & 63] : '=');
  }
  return out;
}

}  // namespace jpeq_display

// shot_test.cpp -- host round-trip test for the TFT screenshot
// encoding.  Builds a synthetic 320x240 frame, encodes it exactly
// as the firmware `shot` command does, prints the dump to stdout;
// run_shot_test.sh converts it with shot_to_png.py and verifies
// pixels.  Build & run: firmware/run_shot_test.sh
#include <cstdio>
#include <cstdint>
#include <vector>

#include "display/shot_encode.hpp"

int main() {
  const int W = 320, H = 240;
  std::vector<uint16_t> px(W * H, 0x0000);
  for (int y = 0; y < 20; ++y)
    for (int x = 0; x < W; ++x) px[y * W + x] = 0x001F;  // title bar
  for (int y = 100; y < 110; ++y)
    for (int x = 50; x < 150; ++x) px[y * W + x] = 0xFFE0;  // yellow box
  px[239 * W + 319] = 0xF800;  // last pixel red
  std::vector<uint8_t> rle = jpeq_display::shot_rle_encode(px.data(), px.size());
  uint32_t crc = jpeq_display::shot_crc32(rle.data(), rle.size());
  std::printf("SHOT-BEGIN w=%d h=%d fmt=rgb565-rle bytes=%u crc32=%08x\n",
              W, H, (unsigned)rle.size(), crc);
  std::string b64 = jpeq_display::shot_base64(rle.data(), rle.size());
  for (size_t i = 0; i < b64.size(); i += 76)
    std::printf("%s\n", b64.substr(i, 76).c_str());
  std::printf("SHOT-END\n");
  return 0;
}

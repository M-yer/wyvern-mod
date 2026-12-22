#pragma once
#include <cstdint>

struct WyvernBlit {
  uint16_t src, dst;
  uint16_t sx, sy, sz, dx, dy, dz;
  uint16_t width, height, depth;
  uint8_t srcMip, dstMip;
};

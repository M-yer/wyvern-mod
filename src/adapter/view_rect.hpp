#pragma once
#include <algorithm>
#include <cstdint>

namespace wyvern::adapter {

// A fixed Android surface can be larger than RenderDragon's logical backbuffer.
// Map shared edges identically so adjacent scissors have neither gaps nor overlap.
inline void scaleBackbufferRect(uint16_t rect[4], uint32_t width, uint32_t height,
                                uint32_t surfaceWidth, uint32_t surfaceHeight) {
  auto scale = [](uint16_t &origin, uint16_t &length, uint32_t src, uint32_t dst) {
    if (!src || !dst || src == dst) return;
    auto edge = [&](uint32_t p) {
      return std::min<uint64_t>(UINT16_MAX, (uint64_t(p) * dst + src / 2) / src);
    };
    const auto start = edge(origin);
    const auto end = edge(uint32_t(origin) + length);
    if (length) length = std::max<uint64_t>(1, end - start);
    origin = start;
  };
  scale(rect[0], rect[2], width, surfaceWidth);
  scale(rect[1], rect[3], height, surfaceHeight);
}

}  // namespace wyvern::adapter

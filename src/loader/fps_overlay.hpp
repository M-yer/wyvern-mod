#pragma once

#include <cstdint>
#include <vector>

namespace wyvern::fps_overlay {

struct Rect {
  int x = 0;
  int y = 0;
  int w = 0;
  int h = 0;
  bool operator==(const Rect &) const = default;
};

constexpr int kMaxFps = 999;

// 7-segment bit layout:
//    a (bit 0)
//  f   b (bits 5, 1)
//    g (bit 6)
//  e   c (bits 4, 2)
//    d (bit 3)
constexpr uint8_t kSegA = 1u << 0;
constexpr uint8_t kSegB = 1u << 1;
constexpr uint8_t kSegC = 1u << 2;
constexpr uint8_t kSegD = 1u << 3;
constexpr uint8_t kSegE = 1u << 4;
constexpr uint8_t kSegF = 1u << 5;
constexpr uint8_t kSegG = 1u << 6;

// Returns the 7-segment bitmask for digit 0..9 (0 for out-of-range).
uint8_t digitMask(int digit);

// Pure layout helpers in top-left surface coordinates (x right, y down).
// Negative fps clamps to 0; fps > 999 clamps to 999.
Rect backingBox(int fps, int surfW, int surfH);
std::vector<Rect> segments(int fps, int surfW, int surfH);

// Pure rolling ~0.5 s window FPS calculator (no threads).
class FpsCounter {
public:
  static constexpr int64_t kWindowNs = 500'000'000LL;

  int update(uint64_t totalFrames, int64_t nowNs);
  int current() const { return displayedFps_; }
  void reset();

private:
  int64_t windowStartNs_ = 0;
  uint64_t windowStartFrames_ = 0;
  int displayedFps_ = 0;
};

// Live runtime toggle shared between menu, Vulkan backend, and GL eglSwap hook.
void setEnabled(bool on);
bool isEnabled();
void registerOnEnable(void (*callback)());

// Samples status::frames over the ~0.5 s window on the caller's thread (no extra threads).
int sampleCurrentFps();
void resetCounter();

}  // namespace wyvern::fps_overlay

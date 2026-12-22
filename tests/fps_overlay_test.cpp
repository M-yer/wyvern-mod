#include "loader/fps_overlay.hpp"

#include <cassert>
#include <iostream>
#include <vector>

using namespace wyvern;

namespace {

int popcount7(uint8_t m) {
  int n = 0;
  for (int i = 0; i < 7; ++i) n += (m >> i) & 1;
  return n;
}

void checkInside(const fps_overlay::Rect &r, int surfW, int surfH) {
  assert(r.x >= 0);
  assert(r.y >= 0);
  assert(r.w > 0);
  assert(r.h > 0);
  assert(r.x + r.w <= surfW);
  assert(r.y + r.h <= surfH);
}

void checkInsideBox(const fps_overlay::Rect &r, const fps_overlay::Rect &box) {
  assert(r.x >= box.x);
  assert(r.y >= box.y);
  assert(r.x + r.w <= box.x + box.w);
  assert(r.y + r.h <= box.y + box.h);
}

void testDigitMasksAndSegments() {
  using namespace fps_overlay;
  // Exact 7-segment mapping for digits 0-9.
  const uint8_t expected[10] = {
      kSegA | kSegB | kSegC | kSegD | kSegE | kSegF,          // 0 (6)
      kSegB | kSegC,                                          // 1 (2)
      kSegA | kSegB | kSegD | kSegE | kSegG,                  // 2 (5)
      kSegA | kSegB | kSegC | kSegD | kSegG,                  // 3 (5)
      kSegB | kSegC | kSegF | kSegG,                          // 4 (4)
      kSegA | kSegC | kSegD | kSegF | kSegG,                  // 5 (5)
      kSegA | kSegC | kSegD | kSegE | kSegF | kSegG,          // 6 (6)
      kSegA | kSegB | kSegC,                                  // 7 (3)
      kSegA | kSegB | kSegC | kSegD | kSegE | kSegF | kSegG,  // 8 (7)
      kSegA | kSegB | kSegC | kSegD | kSegF | kSegG,          // 9 (6)
  };
  assert(digitMask(-1) == 0);
  assert(digitMask(10) == 0);

  const int surfW = 1920, surfH = 1080;
  for (int d = 0; d <= 9; ++d) {
    assert(digitMask(d) == expected[d]);
    const Rect box = backingBox(d, surfW, surfH);
    const auto segs = segments(d, surfW, surfH);
    checkInside(box, surfW, surfH);
    assert(static_cast<int>(segs.size()) == popcount7(expected[d]));
    for (const auto &r : segs) {
      checkInside(r, surfW, surfH);
      checkInsideBox(r, box);
    }
  }

  // Verify digit 1 uses only right-hand segments (b, c), while digit 0 has both left and right.
  const auto segs0 = segments(0, surfW, surfH);
  const auto segs1 = segments(1, surfW, surfH);
  assert(segs1.size() == 2);
  assert(segs1[0].x == segs1[1].x);        // b and c share x
  assert(segs1[0].y < segs1[1].y);         // b above c
  assert(segs0.size() == 6);
  // Digit 0's horizontal bar a has larger width than vertical bar b.
  assert(segs0[0].w > segs0[1].w);
}

void testMultiDigitClampAndBounds() {
  using namespace fps_overlay;

  // 2-digit and 3-digit numbers produce the exact sum of per-digit segment counts, laid out left-to-right.
  {
    const auto s60 = segments(60, 1920, 1080);
    assert(s60.size() == 6 + 6);  // '6' (6) + '0' (6)
    const auto s120 = segments(120, 1920, 1080);
    assert(s120.size() == 2 + 5 + 6);  // '1' (2) + '2' (5) + '0' (6)
    const auto s888 = segments(888, 1920, 1080);
    assert(s888.size() == 21);

    // First digit lies strictly to the left of third digit in 120.
    const int d0Right = s120[0].x + s120[0].w;
    const int d2Left = s120[7].x;
    assert(d0Right < d2Left);

    // Top-left corner placement and ~3% surface height scaling.
    const Rect box120 = backingBox(120, 1920, 1080);
    checkInside(box120, 1920, 1080);
    assert(box120.x < 100 && box120.y < 100);
    assert(box120.h >= 30 && box120.h <= 70);
  }

  // Clamps > 999 to 999 and < 0 to 0.
  {
    assert(segments(1000, 1920, 1080) == segments(999, 1920, 1080));
    assert(segments(99999, 1920, 1080) == segments(999, 1920, 1080));
    assert(backingBox(2500, 1920, 1080) == backingBox(999, 1920, 1080));
    assert(segments(-5, 1920, 1080) == segments(0, 1920, 1080));
    assert(backingBox(-5, 1920, 1080) == backingBox(0, 1920, 1080));
  }

  // Layout stays strictly inside surface across landscape, portrait, small, and degenerate surfaces.
  const int sizes[][2] = {
      {2400, 1080},
      {1080, 2400},
      {1280, 720},
      {640, 360},
      {100, 60},
      {32, 16},
      {20, 10},
  };
  for (const auto &sz : sizes) {
    for (int fps : {0, 7, 60, 144, 888, 1234}) {
      const Rect box = backingBox(fps, sz[0], sz[1]);
      const auto segs = segments(fps, sz[0], sz[1]);
      if (box.w > 0) {
        checkInside(box, sz[0], sz[1]);
        assert(!segs.empty());
        for (const auto &r : segs) {
          checkInside(r, sz[0], sz[1]);
          checkInsideBox(r, box);
        }
      } else {
        assert(segs.empty());
      }
    }
  }

  // Zero / negative / impossibly tiny surfaces produce no rects.
  assert(segments(60, 0, 1080).empty());
  assert(segments(60, 1920, 0).empty());
  assert(segments(60, -100, 100).empty());
  assert(segments(888, 3, 3).empty());
  assert(backingBox(60, 0, 0).w == 0);
}

void testFpsCounterWindow() {
  using namespace fps_overlay;
  FpsCounter counter;
  constexpr int64_t kMs = 1'000'000LL;

  // Initial anchor: 0 frames at t=1000ms.
  assert(counter.update(0, 1000 * kMs) == 0);
  // Before 500ms elapses, holds previous value (0).
  assert(counter.update(15, 1250 * kMs) == 0);
  assert(counter.update(29, 1499 * kMs) == 0);
  // At 500ms elapsed: 30 frames / 0.5s = 60 FPS.
  assert(counter.update(30, 1500 * kMs) == 60);
  // Holds 60 during next sub-window.
  assert(counter.update(45, 1750 * kMs) == 60);
  // Next 500ms: 60 frames / 0.5s = 120 FPS.
  assert(counter.update(90, 2000 * kMs) == 120);
  // Rounded integer: 29 frames / 0.5s = 58 FPS; 31 / 0.51 = 60.78 -> 61 FPS.
  assert(counter.update(121, 2510 * kMs) == 61);
  // Clamps > 999.
  assert(counter.update(121 + 1000, 3010 * kMs) == 999);
  // Zero frames over 500ms -> 0 FPS.
  assert(counter.update(121 + 1000, 3510 * kMs) == 0);
  // Counter reset / backward clock does not underflow.
  assert(counter.update(5, 3400 * kMs) == 0);
}

void testEnableCallback() {
  using namespace fps_overlay;
  static int callbackCalls = 0;
  callbackCalls = 0;
  registerOnEnable([] { ++callbackCalls; });
  setEnabled(false);
  assert(!isEnabled() && callbackCalls == 0);
  setEnabled(true);
  assert(isEnabled() && callbackCalls == 1);
  setEnabled(false);
  assert(!isEnabled() && callbackCalls == 1);
  registerOnEnable(nullptr);
}

}  // namespace

int main() {
  testDigitMasksAndSegments();
  testMultiDigitClampAndBounds();
  testFpsCounterWindow();
  testEnableCallback();
  std::cout << "[PASS] fps_overlay: 7-segment digits 0-9, bounds, 3-digit & clamp, 0.5s FPS counter\n";
  return 0;
}

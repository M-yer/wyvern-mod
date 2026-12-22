#pragma once

#include <cstdint>

namespace wyvern::boost {

inline constexpr int32_t kMinValidSurfaceDim = 64;
inline constexpr int32_t kMaxValidSurfaceDim = 16384;
inline constexpr int32_t kMinScaledShortSide = 64;

struct ScaledDimensions {
  int32_t width = 0;
  int32_t height = 0;
  bool valid = false;
};

// Computes scaled render dimensions from native (width, height) and scalePercent (50..100).
// Enforces bounds checks ([64, 16384]), rounds to even pixels (friendly for Mali 16x16 tiles),
// and preserves a >= 64px short-side floor while never exceeding native dimensions.
ScaledDimensions computeScaledDimensions(int32_t nativeW, int32_t nativeH, int scalePercent);

// Adjusts a ViewDesc float[4] viewport {x, y, w, h} from FrameBuilder::endFrame when the view
// still carries native dimensions after ResizeLambdaRun scaled the render target.
// Returns true if the viewport was modified; leaves already-scaled or small offscreen viewports untouched.
bool adjustViewportRect(float vp[4],
                        int32_t nativeW,
                        int32_t nativeH,
                        int32_t scaledW,
                        int32_t scaledH);

}  // namespace wyvern::boost

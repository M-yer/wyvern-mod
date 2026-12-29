#include "render_scale_math.hpp"

#include <algorithm>
#include <cmath>

namespace wyvern::boost {
namespace {

int32_t roundEvenClamped(double v, int32_t lo, int32_t hi) {
  int32_t rounded = static_cast<int32_t>(std::llround(v));
  // Align to even pixel when room permits, without violating bounds.
  if (rounded > lo && (rounded & 1) != 0) {
    rounded = (rounded + 1 <= hi) ? (rounded + 1) : (rounded - 1);
  }
  return std::clamp(rounded, lo, hi);
}

}  // namespace

ScaledDimensions computeScaledDimensions(int32_t nativeW, int32_t nativeH, int scalePercent) {
  if (nativeW < kMinValidSurfaceDim || nativeH < kMinValidSurfaceDim ||
      nativeW > kMaxValidSurfaceDim || nativeH > kMaxValidSurfaceDim) {
    return {0, 0, false};
  }
  const int clampedScale = std::clamp(scalePercent, 50, 100);
  if (clampedScale >= 100) {
    return {nativeW, nativeH, true};
  }

  double factor = static_cast<double>(clampedScale) / 100.0;
  const int32_t shortSide = std::min(nativeW, nativeH);
  const double minFactor = static_cast<double>(kMinScaledShortSide) / static_cast<double>(shortSide);
  if (factor < minFactor) {
    factor = std::min(1.0, minFactor);
  }

  const int32_t w = roundEvenClamped(static_cast<double>(nativeW) * factor, kMinScaledShortSide, nativeW);
  const int32_t h = roundEvenClamped(static_cast<double>(nativeH) * factor, kMinScaledShortSide, nativeH);
  return {w, h, true};
}

}  // namespace wyvern::boost

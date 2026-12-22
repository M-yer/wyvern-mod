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

bool approxEq(float a, float b, float tol) {
  return std::fabs(a - b) <= tol;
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

bool adjustViewportRect(float vp[4],
                        int32_t nativeW,
                        int32_t nativeH,
                        int32_t scaledW,
                        int32_t scaledH) {
  if (!vp) return false;
  if (nativeW < kMinValidSurfaceDim || nativeH < kMinValidSurfaceDim ||
      scaledW < kMinScaledShortSide || scaledH < kMinScaledShortSide ||
      scaledW > nativeW || scaledH > nativeH) {
    return false;
  }
  if (scaledW == nativeW && scaledH == nativeH) {
    return false;
  }

  const float vx = vp[0];
  const float vy = vp[1];
  const float vw = vp[2];
  const float vh = vp[3];
  if (!std::isfinite(vx) || !std::isfinite(vy) || !std::isfinite(vw) || !std::isfinite(vh)) {
    return false;
  }
  if (vw <= 0.0f || vh <= 0.0f) {
    return false;
  }

  const float fnW = static_cast<float>(nativeW);
  const float fnH = static_cast<float>(nativeH);
  const float fsW = static_cast<float>(scaledW);
  const float fsH = static_cast<float>(scaledH);
  constexpr float kTol = 1.5f;

  const float sx = fsW / fnW;
  const float sy = fsH / fnH;

  // Case 1: Full-screen viewport still carrying native dimensions.
  if (approxEq(vw, fnW, kTol) && approxEq(vh, fnH, kTol)) {
    vp[0] = std::clamp(vx * sx, 0.0f, fsW);
    vp[1] = std::clamp(vy * sy, 0.0f, fsH);
    vp[2] = fsW;
    vp[3] = fsH;
    return true;
  }

  // Case 2: Sub-viewport positioned/sized in native space that extends past the scaled target,
  // while still fitting within native bounds. Avoid touching already-scaled rects or small FBOs.
  const bool fitsNative =
      (vx >= -kTol) && (vy >= -kTol) && (vx + vw <= fnW + kTol) && (vy + vh <= fnH + kTol);
  const bool exceedsScaled = (vx + vw > fsW + kTol) || (vy + vh > fsH + kTol);
  if (fitsNative && exceedsScaled) {
    const float nx = std::clamp(vx * sx, 0.0f, fsW);
    const float ny = std::clamp(vy * sy, 0.0f, fsH);
    const float nw = std::clamp(vw * sx, 1.0f, fsW - nx);
    const float nh = std::clamp(vh * sy, 1.0f, fsH - ny);
    vp[0] = nx;
    vp[1] = ny;
    vp[2] = nw;
    vp[3] = nh;
    return true;
  }

  return false;
}

}  // namespace wyvern::boost

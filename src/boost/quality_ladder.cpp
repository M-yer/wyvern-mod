#include "quality_ladder.hpp"

#include <algorithm>
#include <cmath>

namespace wyvern::boost {

QualityLadder::QualityLadder(const QualityLadderParams &params) : mParams(params) {
  mParams.baseScale = std::clamp(mParams.baseScale, 50, 100);
  mParams.minScale = std::clamp(mParams.minScale, 50, mParams.baseScale);
  mParams.stepPercent = std::max(1, mParams.stepPercent);
  if (mParams.stepUpSustainSec < 0.0) mParams.stepUpSustainSec = 0.0;
  if (mParams.stepDownCooldownSec < 0.0) mParams.stepDownCooldownSec = 0.0;
  mCurrentScale = mParams.baseScale;
}

LadderDecision QualityLadder::update(float headroom, double nowSec) {
  LadderDecision out;
  out.oldScale = mCurrentScale;
  out.newScale = mCurrentScale;
  out.headroom = headroom;

  if (!mParams.adaptive) {
    return out;
  }
  // AThermal_getThermalHeadroom returns NaN when unsupported or polled too rapidly.
  if (!std::isfinite(headroom) || headroom < 0.0f || !std::isfinite(nowSec)) {
    return out;
  }

  if (headroom > mParams.stepDownHeadroom) {
    // High thermal pressure: cancel any cool recovery window.
    mCoolTracking = false;

    const bool cooldownReady =
        !mHasSteppedDown || (nowSec - mLastStepDownSec) >= mParams.stepDownCooldownSec;
    if (cooldownReady && mCurrentScale > mParams.minScale) {
      const int next = std::max(mParams.minScale, mCurrentScale - mParams.stepPercent);
      if (next != mCurrentScale) {
        out.changed = true;
        out.direction = LadderDirection::StepDown;
        out.oldScale = mCurrentScale;
        out.newScale = next;
        mCurrentScale = next;
        mHasSteppedDown = true;
        mLastStepDownSec = nowSec;
      }
    }
    return out;
  }

  if (headroom < mParams.stepUpHeadroom) {
    if (mCurrentScale >= mParams.baseScale) {
      mCoolTracking = false;
      return out;
    }
    if (!mCoolTracking) {
      mCoolTracking = true;
      mCoolStartSec = nowSec;
      return out;
    }
    if ((nowSec - mCoolStartSec) >= mParams.stepUpSustainSec) {
      const int next = std::min(mParams.baseScale, mCurrentScale + mParams.stepPercent);
      if (next != mCurrentScale) {
        out.changed = true;
        out.direction = LadderDirection::StepUp;
        out.oldScale = mCurrentScale;
        out.newScale = next;
        mCurrentScale = next;
        // Require another full sustain window before stepping up again.
        mCoolStartSec = nowSec;
        if (mCurrentScale >= mParams.baseScale) {
          mCoolTracking = false;
        }
      }
    }
    return out;
  }

  // Hysteresis band [stepUpHeadroom, stepDownHeadroom]: hold current scale and reset cool window.
  mCoolTracking = false;
  return out;
}

}  // namespace wyvern::boost

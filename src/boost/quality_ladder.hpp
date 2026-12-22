#pragma once

namespace wyvern::boost {

inline int heatCap(int base, int steps) {
  int cap = base;
  while (steps-- > 0 && cap > 30) cap = cap > 60 ? 60 : cap > 45 ? 45 : 30;
  return cap;
}

struct QualityLadderParams {
  int baseScale = 75;                  // Configured target renderScale (50..100)
  int minScale = 55;                   // Floor scale for thermal step-down (50..baseScale)
  int stepPercent = 5;                 // Step increment/decrement (%)
  bool adaptive = true;                // If false, scale stays pinned at baseScale
  float stepDownHeadroom = 0.85f;      // Headroom > 0.85 -> step down 5%
  float stepUpHeadroom = 0.60f;        // Headroom < 0.60 sustained -> step up 5%
  double stepUpSustainSec = 30.0;      // Continuous time below 0.60 required before stepping up
  double stepDownCooldownSec = 2.0;    // Minimum interval between consecutive step-downs
};

enum class LadderDirection {
  None,
  StepDown,
  StepUp,
};

struct LadderDecision {
  bool changed = false;
  LadderDirection direction = LadderDirection::None;
  int oldScale = 75;
  int newScale = 75;
  float headroom = 0.0f;
};

// Pure deterministic adaptive thermal quality ladder (polled every ~2 s with AThermal_getThermalHeadroom).
class QualityLadder {
public:
  explicit QualityLadder(const QualityLadderParams &params = {});

  // Feeds one headroom observation at monotonic time `nowSec`.
  // Ignores NaN / negative headroom values cleanly without altering timers.
  LadderDecision update(float headroom, double nowSec);

  int currentScale() const noexcept { return mCurrentScale; }
  int baseScale() const noexcept { return mParams.baseScale; }
  int minScale() const noexcept { return mParams.minScale; }
  bool adaptive() const noexcept { return mParams.adaptive; }

private:
  QualityLadderParams mParams;
  int mCurrentScale = 75;
  bool mHasSteppedDown = false;
  double mLastStepDownSec = 0.0;
  bool mCoolTracking = false;
  double mCoolStartSec = 0.0;
};

}  // namespace wyvern::boost

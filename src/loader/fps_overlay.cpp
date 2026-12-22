#include "loader/fps_overlay.hpp"

#include "loader/diagnostics.hpp"
#include "loader/status.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <ctime>
#include <mutex>

namespace wyvern::fps_overlay {
namespace {

constexpr uint8_t kDigitMasks[10] = {
    kSegA | kSegB | kSegC | kSegD | kSegE | kSegF,          // 0
    kSegB | kSegC,                                          // 1
    kSegA | kSegB | kSegD | kSegE | kSegG,                  // 2
    kSegA | kSegB | kSegC | kSegD | kSegG,                  // 3
    kSegB | kSegC | kSegF | kSegG,                          // 4
    kSegA | kSegC | kSegD | kSegF | kSegG,                  // 5
    kSegA | kSegC | kSegD | kSegE | kSegF | kSegG,          // 6
    kSegA | kSegB | kSegC,                                  // 7
    kSegA | kSegB | kSegC | kSegD | kSegE | kSegF | kSegG,  // 8
    kSegA | kSegB | kSegC | kSegD | kSegF | kSegG,          // 9
};

struct Layout {
  bool valid = false;
  int digits[3] = {0, 0, 0};
  int numDigits = 0;
  int digitW = 0;
  int digitH = 0;
  int thickness = 0;
  int gap = 0;
  int pad = 0;
  Rect box{};
};

Layout computeLayout(int fps, int surfW, int surfH) {
  Layout out{};
  if (surfW <= 0 || surfH <= 0) return out;

  const int clamped = std::clamp(fps, 0, kMaxFps);
  if (clamped >= 100) {
    out.digits[0] = clamped / 100;
    out.digits[1] = (clamped / 10) % 10;
    out.digits[2] = clamped % 10;
    out.numDigits = 3;
  } else if (clamped >= 10) {
    out.digits[0] = clamped / 10;
    out.digits[1] = clamped % 10;
    out.numDigits = 2;
  } else {
    out.digits[0] = clamped;
    out.numDigits = 1;
  }

  auto build = [&](int h, int margin) {
    Layout l = out;
    l.digitH = std::max(5, h);
    l.thickness = std::max(1, l.digitH / 6);
    if (l.thickness * 3 > l.digitH) l.thickness = std::max(1, l.digitH / 3);
    l.digitW = std::max(l.thickness * 3, static_cast<int>(std::lround(l.digitH * 0.58)));
    l.gap = std::max(1, l.digitW / 3);
    l.pad = std::max(1, l.thickness);
    l.box.x = margin;
    l.box.y = margin;
    l.box.w = l.pad * 2 + l.numDigits * l.digitW + (l.numDigits - 1) * l.gap;
    l.box.h = l.pad * 2 + l.digitH;
    l.valid = (l.box.x >= 0 && l.box.y >= 0 &&
               l.box.x + l.box.w <= surfW &&
               l.box.y + l.box.h <= surfH);
    return l;
  };

  // Target ~3% of surface height per digit, with top-left margin clear of rounded corners.
  int targetH = std::max(7, static_cast<int>(std::lround(static_cast<double>(surfH) * 0.032)));
  int margin = std::clamp(surfH / 45, 2, 28);
  Layout l = build(targetH, margin);
  if (l.valid) return l;

  // Shrink margin first, then digit height, so narrow/tiny surfaces still stay strictly in bounds.
  for (int h = targetH; h >= 5; --h) {
    l = build(h, std::min(margin, std::min(surfW, surfH) / 10));
    if (l.valid) return l;
    l = build(h, 0);
    if (l.valid) return l;
  }
  return out;
}

int64_t monotonicNowNs() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000LL + static_cast<int64_t>(ts.tv_nsec);
}

std::atomic<bool> gEnabled{false};
std::atomic<void (*)()> gOnEnable{nullptr};
std::mutex gCounterMutex;
FpsCounter gCounter;

}  // namespace

uint8_t digitMask(int digit) {
  if (digit < 0 || digit > 9) return 0;
  return kDigitMasks[digit];
}

Rect backingBox(int fps, int surfW, int surfH) {
  const Layout l = computeLayout(fps, surfW, surfH);
  return l.valid ? l.box : Rect{};
}

std::vector<Rect> segments(int fps, int surfW, int surfH) {
  std::vector<Rect> out;
  const Layout l = computeLayout(fps, surfW, surfH);
  if (!l.valid) return out;

  out.reserve(static_cast<size_t>(l.numDigits) * 7u);
  const int t = l.thickness;
  const int w = l.digitW;
  const int h = l.digitH;
  const int baseY = l.box.y + l.pad;
  const int midY = baseY + (h - t) / 2;
  const int upperH = midY - baseY + t;
  const int lowerH = baseY + h - midY;

  for (int i = 0; i < l.numDigits; ++i) {
    const uint8_t mask = digitMask(l.digits[i]);
    const int dx = l.box.x + l.pad + i * (w + l.gap);
    if (mask & kSegA) out.push_back(Rect{dx, baseY, w, t});
    if (mask & kSegB) out.push_back(Rect{dx + w - t, baseY, t, upperH});
    if (mask & kSegC) out.push_back(Rect{dx + w - t, midY, t, lowerH});
    if (mask & kSegD) out.push_back(Rect{dx, baseY + h - t, w, t});
    if (mask & kSegE) out.push_back(Rect{dx, midY, t, lowerH});
    if (mask & kSegF) out.push_back(Rect{dx, baseY, t, upperH});
    if (mask & kSegG) out.push_back(Rect{dx, midY, w, t});
  }
  return out;
}

int FpsCounter::update(uint64_t totalFrames, int64_t nowNs) {
  if (windowStartNs_ == 0 || nowNs < windowStartNs_ || totalFrames < windowStartFrames_) {
    windowStartNs_ = nowNs;
    windowStartFrames_ = totalFrames;
    return displayedFps_;
  }
  const int64_t elapsedNs = nowNs - windowStartNs_;
  if (elapsedNs >= kWindowNs) {
    const uint64_t delta = totalFrames - windowStartFrames_;
    const double elapsedSec = static_cast<double>(elapsedNs) * 1e-9;
    FpsStats sample;
    sample.sample(delta, elapsedSec);
    displayedFps_ = static_cast<int>(std::clamp<long>(std::lround(sample.current), 0L, kMaxFps));
    windowStartNs_ = nowNs;
    windowStartFrames_ = totalFrames;
  }
  return displayedFps_;
}

void FpsCounter::reset() {
  windowStartNs_ = 0;
  windowStartFrames_ = 0;
  displayedFps_ = 0;
}

void setEnabled(bool on) {
  gEnabled.store(on, std::memory_order_release);
  if (on) {
    if (auto cb = gOnEnable.load(std::memory_order_acquire)) {
      cb();
    }
  }
}

bool isEnabled() {
  return gEnabled.load(std::memory_order_acquire);
}

void registerOnEnable(void (*callback)()) {
  gOnEnable.store(callback, std::memory_order_release);
}

int sampleCurrentFps() {
  const uint64_t frames = status::frames.load(std::memory_order_relaxed);
  const int64_t now = monotonicNowNs();
  std::lock_guard lock(gCounterMutex);
  return gCounter.update(frames, now);
}

void resetCounter() {
  std::lock_guard lock(gCounterMutex);
  gCounter.reset();
}

}  // namespace wyvern::fps_overlay

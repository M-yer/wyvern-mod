#pragma once

#include "proxy/thunk_table.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>

namespace wyvern {

inline const char *slotLabel(uint32_t slot) noexcept {
  switch (slot) {
    case 0:  return "dtor";
    case 1:  return "deletingDtor";
    case 2:  return "getRendererType";
    case 3:  return "getRendererName";
    case 5:  return "getRendererName5";
    case 7:  return "flip";
    case 9:  return "shutdownCtx";
    case 10: return "initCtx";
    case 23: return "createShader";
    case 25: return "createProgram";
    case 27: return "createTexture";
    case 51: return "submit";
    default: return nullptr;
  }
}

struct PeriodSnapshot {
  uint64_t elapsedMs = 0;
  uint64_t frames = 0;
  uint64_t submits = 0;
  uint64_t totalCalls = 0;
  uint64_t renderItemsSum = 0;
  uint64_t renderItemsSamples = 0;
  uint32_t lastRenderItems = 0;
  bool itemProbeEnabled = false;
  std::array<uint64_t, kRendererSlotCount> slotCalls{};
};

class ProxyStats {
public:
  void reset(uint32_t firstCallsToLog, bool itemProbeEnabled, int64_t startNs) noexcept {
    mFirstCallsLimit.store(firstCallsToLog, std::memory_order_relaxed);
    mItemProbeEnabled.store(itemProbeEnabled, std::memory_order_relaxed);
    mLastReportNs.store(startNs, std::memory_order_relaxed);
    mAnyCalls.store(0, std::memory_order_relaxed);
    mRenderItemsSum.store(0, std::memory_order_relaxed);
    mRenderItemsSamples.store(0, std::memory_order_relaxed);
    mLastRenderItems.store(0, std::memory_order_relaxed);
    for (size_t i = 0; i < kRendererSlotCount; ++i) {
      mTotalCalls[i].store(0, std::memory_order_relaxed);
      mWindowCalls[i].store(0, std::memory_order_relaxed);
    }
  }

  // Records a call to `slot`. Returns the 1-based total call number for that slot
  // if it should be logged individually (<= firstCallsLimit), else 0.
  uint64_t recordCall(uint32_t slot,
                      std::optional<uint32_t> renderItems = std::nullopt) noexcept {
    if (slot >= kRendererSlotCount) return 0;
    const uint64_t seq = mTotalCalls[slot].fetch_add(1, std::memory_order_relaxed) + 1;
    mWindowCalls[slot].fetch_add(1, std::memory_order_relaxed);
    mAnyCalls.fetch_add(1, std::memory_order_relaxed);
    if (renderItems.has_value()) {
      mRenderItemsSum.fetch_add(*renderItems, std::memory_order_relaxed);
      mRenderItemsSamples.fetch_add(1, std::memory_order_relaxed);
      mLastRenderItems.store(*renderItems, std::memory_order_relaxed);
    }
    const uint32_t limit = mFirstCallsLimit.load(std::memory_order_relaxed);
    return (seq <= limit) ? seq : 0;
  }

  // Returns true if this call is a good time to check the monotonic clock
  // without paying a vDSO call on every tiny getter.
  bool shouldCheckClock(uint32_t slot) const noexcept {
    if (slot == kFlipSlot || slot == kSubmitSlot) return true;
    return (mAnyCalls.load(std::memory_order_relaxed) & 0xFFu) == 0u;
  }

  // If at least `intervalNs` has elapsed since the previous report, atomically
  // claims the window, drains per-window counters into `out`, and returns true.
  bool tryTakePeriod(int64_t nowNs, int64_t intervalNs, PeriodSnapshot &out) noexcept {
    int64_t prev = mLastReportNs.load(std::memory_order_relaxed);
    if (nowNs - prev < intervalNs) return false;
    if (!mLastReportNs.compare_exchange_strong(prev, nowNs, std::memory_order_acq_rel)) {
      return false;
    }
    drainWindow(static_cast<uint64_t>(nowNs - prev) / 1000000ull, out);
    return true;
  }

  // Unconditionally drains current window counters (e.g. on renderer teardown).
  void drainNow(int64_t nowNs, PeriodSnapshot &out) noexcept {
    const int64_t prev = mLastReportNs.exchange(nowNs, std::memory_order_acq_rel);
    const uint64_t elapsedMs = (nowNs > prev) ? static_cast<uint64_t>(nowNs - prev) / 1000000ull : 0;
    drainWindow(elapsedMs, out);
  }

  static std::string formatSnapshot(const PeriodSnapshot &snap) {
    char head[256];
    if (snap.itemProbeEnabled) {
      if (snap.renderItemsSamples > 0) {
        const uint64_t avg = snap.renderItemsSum / snap.renderItemsSamples;
        std::snprintf(head, sizeof(head),
                      "stats (%llums): frames=%llu submits=%llu calls=%llu items_avg=%llu items_last=%u",
                      static_cast<unsigned long long>(snap.elapsedMs),
                      static_cast<unsigned long long>(snap.frames),
                      static_cast<unsigned long long>(snap.submits),
                      static_cast<unsigned long long>(snap.totalCalls),
                      static_cast<unsigned long long>(avg),
                      snap.lastRenderItems);
      } else {
        std::snprintf(head, sizeof(head),
                      "stats (%llums): frames=%llu submits=%llu calls=%llu items=unreadable",
                      static_cast<unsigned long long>(snap.elapsedMs),
                      static_cast<unsigned long long>(snap.frames),
                      static_cast<unsigned long long>(snap.submits),
                      static_cast<unsigned long long>(snap.totalCalls));
      }
    } else {
      std::snprintf(head, sizeof(head),
                    "stats (%llums): frames=%llu submits=%llu calls=%llu items=off",
                    static_cast<unsigned long long>(snap.elapsedMs),
                    static_cast<unsigned long long>(snap.frames),
                    static_cast<unsigned long long>(snap.submits),
                    static_cast<unsigned long long>(snap.totalCalls));
    }

    std::string out(head);
    bool firstSlot = true;
    for (size_t i = 0; i < kRendererSlotCount; ++i) {
      if (snap.slotCalls[i] == 0) continue;
      if (firstSlot) {
        out.append(" slots[");
        firstSlot = false;
      } else {
        out.push_back(' ');
      }
      char item[48];
      std::snprintf(item, sizeof(item), "%zu:%llu", i,
                    static_cast<unsigned long long>(snap.slotCalls[i]));
      out.append(item);
    }
    if (!firstSlot) out.push_back(']');
    return out;
  }

private:
  void drainWindow(uint64_t elapsedMs, PeriodSnapshot &out) noexcept {
    out = PeriodSnapshot{};
    out.elapsedMs = elapsedMs;
    out.itemProbeEnabled = mItemProbeEnabled.load(std::memory_order_relaxed);
    out.renderItemsSum = mRenderItemsSum.exchange(0, std::memory_order_relaxed);
    out.renderItemsSamples = mRenderItemsSamples.exchange(0, std::memory_order_relaxed);
    out.lastRenderItems = mLastRenderItems.load(std::memory_order_relaxed);
    for (size_t i = 0; i < kRendererSlotCount; ++i) {
      const uint64_t c = mWindowCalls[i].exchange(0, std::memory_order_relaxed);
      out.slotCalls[i] = c;
      out.totalCalls += c;
    }
    out.frames = out.slotCalls[kFlipSlot];
    out.submits = out.slotCalls[kSubmitSlot];
  }

  std::atomic<uint32_t> mFirstCallsLimit{3};
  std::atomic<bool> mItemProbeEnabled{false};
  std::atomic<int64_t> mLastReportNs{0};
  std::atomic<uint64_t> mAnyCalls{0};
  std::atomic<uint64_t> mRenderItemsSum{0};
  std::atomic<uint64_t> mRenderItemsSamples{0};
  std::atomic<uint32_t> mLastRenderItems{0};
  std::array<std::atomic<uint64_t>, kRendererSlotCount> mTotalCalls{};
  std::array<std::atomic<uint64_t>, kRendererSlotCount> mWindowCalls{};
};

}  // namespace wyvern

#pragma once

#include "abi/rd_1_26_70.h"

#include <cstddef>
#include <cstdint>
#include <optional>

#if defined(__linux__) || defined(__ANDROID__)
#include <sys/uio.h>
#include <unistd.h>
#endif

namespace wyvern {

// Guarded offset table for reading bgfx::Frame fields (sourced from src/abi/rd_1_26_70.h).
struct FrameOffsetTable {
  bool enabled = false;
  uintptr_t numRenderItemsOffset = 0;
  uint32_t maxPlausibleItems = wyvern::abi::rd_1_26_70::kMaxDrawCalls;
};

// Shared 70.3/71.1 offset from src/abi/rd_1_26_70.h (`Frame + 0xdd57e8`).
inline constexpr uintptr_t kFrameNumRenderItemsOffset =
    offsetof(wyvern::abi::rd_1_26_70::Frame, numRenderItems);

inline FrameOffsetTable makeFrameOffsetTable(bool enableProbe) noexcept {
  FrameOffsetTable table{};
  if (enableProbe) {
    table.enabled = true;
    table.numRenderItemsOffset = kFrameNumRenderItemsOffset;
  }
  return table;
}

inline uintptr_t untagPointer(const void *p) noexcept {
  return reinterpret_cast<uintptr_t>(p) & 0x00FFFFFFFFFFFFFFULL;
}

inline bool safeReadMemory(const void *addr, void *out, size_t size) noexcept {
  if (!addr || !out || size == 0) return false;
#if defined(__linux__) || defined(__ANDROID__)
  iovec local{out, size};
  iovec remote{reinterpret_cast<void *>(untagPointer(addr)), size};
  return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(size);
#else
  return false;
#endif
}

inline std::optional<uint32_t> tryReadFrameRenderItemCount(
    const FrameOffsetTable &table, const void *framePtr) noexcept {
  if (!table.enabled || table.numRenderItemsOffset == 0 || !framePtr) {
    return std::nullopt;
  }
  const auto base = untagPointer(framePtr);
  if (base < 0x10000u) return std::nullopt;
  uint32_t value = 0;
  const auto *target = reinterpret_cast<const uint8_t *>(base + table.numRenderItemsOffset);
  if (!safeReadMemory(target, &value, sizeof(value))) {
    return std::nullopt;
  }
  if (value > table.maxPlausibleItems) {
    return std::nullopt;
  }
  return value;
}

}  // namespace wyvern

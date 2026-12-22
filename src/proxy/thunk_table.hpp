#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace wyvern {

inline constexpr size_t kRendererSlotCount = 59;
inline constexpr size_t kFlipSlot = 7;
inline constexpr size_t kSubmitSlot = 51;
inline constexpr size_t kVtableHeaderWords = 2;

// Layout of registers saved by wyvern_thunk_common at [sp + 0x10].
struct CallArgs {
  uint64_t x[9];  // x0..x7 argument regs + x8 indirect result ptr
};

// Itanium C++ ABI vtable layout: 2 prefix header words (offset-to-top, RTTI)
// immediately followed by 59 virtual function pointers.
struct alignas(16) ProxyVtableLayout {
  void *header[kVtableHeaderWords]{};
  void *slots[kRendererSlotCount]{};

  void *const *vptr() const noexcept { return slots; }
  void **vptr() noexcept { return slots; }
};

struct VtableValidation {
  void *expectedFlip = nullptr;
  void *expectedSubmit = nullptr;
};

// Validates and populates `out` from `realVtable` and `thunkTable`.
// Copies the 2 Itanium ABI prefix words (`realVtable[-2]`, `realVtable[-1]`)
// and verifies all 59 real entries and thunk entries are non-null and that
// all 59 thunks are distinct.
inline bool buildProxyVtable(ProxyVtableLayout &out,
                             void *const *realVtable,
                             void *const *thunkTable,
                             size_t slotCount = kRendererSlotCount,
                             VtableValidation check = {}) noexcept {
  if (!realVtable || !thunkTable || slotCount != kRendererSlotCount) {
    return false;
  }
  if (check.expectedFlip && realVtable[kFlipSlot] != check.expectedFlip) {
    return false;
  }
  if (check.expectedSubmit && realVtable[kSubmitSlot] != check.expectedSubmit) {
    return false;
  }

  for (size_t i = 0; i < kRendererSlotCount; ++i) {
    if (!realVtable[i] || !thunkTable[i]) {
      return false;
    }
    for (size_t j = 0; j < i; ++j) {
      if (thunkTable[i] == thunkTable[j]) {
        return false;
      }
    }
  }

  out.header[0] = realVtable[-2];
  out.header[1] = realVtable[-1];
  for (size_t i = 0; i < kRendererSlotCount; ++i) {
    out.slots[i] = thunkTable[i];
  }
  return true;
}

// In-place vptr swap preserves object identity (same `this` pointer as s_renderGL).
inline void *const *readObjectVptr(const void *obj) noexcept {
  if (!obj) return nullptr;
  void *const *vptr = nullptr;
  std::memcpy(&vptr, obj, sizeof(vptr));
  return vptr;
}

inline bool writeObjectVptr(void *obj, void *const *vptr) noexcept {
  if (!obj || !vptr) return false;
  std::memcpy(obj, &vptr, sizeof(vptr));
  return true;
}

}  // namespace wyvern

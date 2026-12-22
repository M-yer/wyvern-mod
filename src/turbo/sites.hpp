#pragma once
#include "loader/resolve.hpp"
#include <cstring>

namespace wyvern::turbo {
// Guard both PLT stubs and the call returning to the View::clear.flags load.
inline bool sitesMatch(uintptr_t base, const TurboSites &s) {
  return !std::memcmp(reinterpret_cast<void *>(base + s.viewportPlt), s.viewport, sizeof s.viewport) &&
         !std::memcmp(reinterpret_cast<void *>(base + s.bindPlt), s.bind, sizeof s.bind) &&
         !std::memcmp(reinterpret_cast<void *>(base + s.viewportReturn - 4), s.call, sizeof s.call);
}
}  // namespace wyvern::turbo

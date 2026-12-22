#pragma once

#include <cstdint>
#include <span>

namespace wyvern {
using Bytes = std::span<const uint8_t>;

struct TurboSites {
  uintptr_t viewportPlt, bindPlt, viewportReturn;
  uint32_t viewport[4], bind[4], call[2];
};

struct Build {
  uint8_t id[20];
  const char *version;
  uintptr_t factory, destroy, glTable, flip, submit;
  uintptr_t platformData, caps, allocator, astc, bimg, shutdownEnd;
  uintptr_t resize, endFrame, refresh, setResolution, setRenderResolution;
  TurboSites turbo;
};

const Build *matchBuild(Bytes notes);
struct Matches {
  unsigned factories{}, destroys{};
  uintptr_t factory{}, destroy{};
  void scan(Bytes code, uintptr_t rva);
  bool verified(const Build &build) const {
    return factories == 1 && destroys == 1 && factory == build.factory && destroy == build.destroy;
  }
};

enum class ResolveStatus {
  Ok,
  LibNotFound,
  BuildIdMismatch,
  SigMismatch,
};

struct Targets {
  ResolveStatus status{ResolveStatus::LibNotFound};
  const Build *build{};
  uintptr_t base{};
  void *factory{}, *destroy{};
  Matches matches{};
};
// Boost may run after the renderer hooks have patched the entry signatures.
struct GameImage {
  const Build *build;
  uintptr_t base;
};
GameImage identifyGame();
Targets resolve();
}  // namespace wyvern

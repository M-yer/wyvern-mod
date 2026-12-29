#pragma once

// Host WSI fixture. The game owns the initial reference. Once the last
// reference is released, even attempting to acquire the address is a bug.
#include <cstdint>
#include <cstdlib>

struct ANativeWindow {
  unsigned refs = 1;
  unsigned acquisitions = 0;
  bool available = true;
  uint32_t currentTransform = 0;     // 0 = use driver's scaps.currentTransform
  uint32_t supportedTransforms = 0;  // 0 = use driver's scaps.supportedTransforms
};

inline void ANativeWindow_acquire(ANativeWindow *window) {
  if (!window->refs) std::abort();
  ++window->refs;
  ++window->acquisitions;
}

inline void ANativeWindow_release(ANativeWindow *window) {
  if (!window->refs) std::abort();
  --window->refs;
}

// Emulate mobile devices that lack optional scaled vertex formats.
inline bool disableScaledVertexFormats = false;

// Host-only render pass audit counters for verifying load/store ops and subpass dependencies.
struct RenderPassAudit {
  unsigned created = 0;
  unsigned allCommandsDeps = 0;
  unsigned computeDeps = 0;
  unsigned vertexDeps = 0;
  unsigned vertexBarriers = 0;
  unsigned stencilDiscardWorkarounds = 0;
  unsigned begun = 0;
  unsigned colorLoadClear = 0;
  unsigned colorLoadLoad = 0;
  unsigned resolveLoadDontCare = 0;
  unsigned resolveLoadOther = 0;
  unsigned msStoreDontCare = 0;
  unsigned msStoreStore = 0;
  unsigned depthLoadClear = 0;
  unsigned depthLoadLoad = 0;
  unsigned depthLoadDontCare = 0;
  unsigned depthStoreDontCare = 0;
  unsigned depthStoreStore = 0;
  unsigned stencilLoadClear = 0;
  unsigned stencilLoadLoad = 0;
  unsigned stencilLoadDontCare = 0;
  unsigned stencilStoreDontCare = 0;
  unsigned stencilStoreStore = 0;
  unsigned finalPresentBottomOfPipe = 0;
  void reset() { *this = {}; }
};
inline RenderPassAudit renderPassAudit{};

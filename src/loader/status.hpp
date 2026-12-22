#pragma once

#include "config.hpp"

#include <atomic>
#include <mutex>

namespace wyvern::status {

struct Snapshot {
  RendererMode mode = RendererMode::Gl;
  std::string gpu = "Unknown";
  std::string vulkan = "Unavailable";
  unsigned tier = 0;
  std::string error;
};

// The menu receives snapshots and a frame count. It never reads the renderer,
// its device pointers, or the Boost timing window.
inline std::atomic<uint64_t> frames{0};
// True once a hook that increments `frames` is installed (proxy flip, Vulkan flip, Boost eglSwap).
inline std::atomic<bool> frameSource{false};
inline std::atomic<RendererMode> active{RendererMode::Gl};
inline std::mutex mutex;
inline Snapshot state;

inline void reset() {
  std::lock_guard lock(mutex);
  state = {};
  frames = 0;
  frameSource = false;
  active = RendererMode::Gl;
}

inline void setMode(RendererMode mode, std::string gpu = {}, std::string version = {}, unsigned tier = 0) {
  std::lock_guard lock(mutex);
  state.mode = mode;
  if (!gpu.empty()) state.gpu = std::move(gpu);
  if (!version.empty()) state.vulkan = std::move(version);
  state.tier = tier;
  active.store(mode, std::memory_order_relaxed);
}

inline void setError(const char *text) {
  std::lock_guard lock(mutex);
  state.error = text;
}

inline Snapshot snapshot() {
  std::lock_guard lock(mutex);
  return state;
}

}  // namespace wyvern::status

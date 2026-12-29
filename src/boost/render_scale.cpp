#include "render_scale.hpp"
#include "../loader/metrics.hpp"
#include "../opt/game_frame.hpp"
#include "../loader/resolve.hpp"

#include "boost_log.hpp"
#include "game_sigs.hpp"

#include <algorithm>
#include <atomic>
#include <thread>

#ifdef __ANDROID__
#include <pl/memory/Hook.hpp>
#include <pl/memory/Signature.hpp>
#endif

namespace wyvern::boost {
namespace {

std::atomic_bool gInstalled{false};
std::atomic<int> gTargetScale{100};
std::atomic<int> gSharpening{kDefaultSharpening};

#ifdef __ANDROID__

using namespace game;

// The preloader rewrites this slot whenever any mod hooks or unhooks the function, so read it on every call.
void *gFrameChain = nullptr;
void *gEndFrameTarget = nullptr;

// Frame producer clock only. Render scale lives in the Vulkan backend: resizing the game itself
// also resized its UI layout, which drew the HUD off screen while touch stayed put.
void frameBuilderEndFrameDetour(void *frameBuilder, void *frameData) {
  metrics::mainFrame();
  opt::gameFrame.fetch_add(1, std::memory_order_relaxed);
  FrameBuilderEndFrameFn orig = nullptr;
  while (!(orig = reinterpret_cast<FrameBuilderEndFrameFn>(__atomic_load_n(&gFrameChain, __ATOMIC_ACQUIRE)))) {
    std::this_thread::yield();
  }
  orig(frameBuilder, frameData);
}

#endif  // __ANDROID__

}  // namespace

bool renderScaleInstall(int initialScalePercent) {
  const int target = initialScalePercent == 0 ? 100 : std::clamp(initialScalePercent, 50, 100);
  gTargetScale.store(target, std::memory_order_relaxed);

#ifndef __ANDROID__
  return false;
#else
  if (gInstalled.load(std::memory_order_acquire)) return true;

  // Re-read only the ELF notes. Renderer entry points may already be hooked.
  const auto image = identifyGame();
  if (!image.build) {
    logWarn("renderScale: unsupported game build, hooks disabled");
    return false;
  }
  const auto address = pl::memory::resolveSignature(sig::FrameBuilderEndFrame, "libminecraftpe.so");
  if (address != image.base + image.build->endFrame) return false;
  auto *hookTarget = reinterpret_cast<void *>(address);
  if (pl::memory::hook(hookTarget, reinterpret_cast<void *>(&frameBuilderEndFrameDetour), &gFrameChain) || !gFrameChain)
    return false;
  gEndFrameTarget = hookTarget;
  // initialScalePercent 0 = timing hook only; it must not enable scaling.
  if (initialScalePercent != 0) gInstalled.store(true, std::memory_order_release);
  return true;
#endif
}

void renderScaleShutdown() {
  gInstalled.store(false, std::memory_order_release);
  gTargetScale.store(100, std::memory_order_relaxed);
#ifdef __ANDROID__
  if (gEndFrameTarget) {
    pl::memory::unhook(gEndFrameTarget, reinterpret_cast<void *>(&frameBuilderEndFrameDetour));
    gEndFrameTarget = nullptr;
  }
#endif
}

void renderScaleSetTarget(int scalePercent) {
  gTargetScale.store(std::clamp(scalePercent, 50, 100), std::memory_order_relaxed);
}

int renderScaleTarget() {
  return gTargetScale.load(std::memory_order_relaxed);
}

void renderScaleSetSharpening(int sharpeningPercent) {
  const int clamped = std::clamp(sharpeningPercent, kMinSharpening, kMaxSharpening);
  gSharpening.store(clamped, std::memory_order_relaxed);
}

int renderScaleSharpening() {
  return gSharpening.load(std::memory_order_relaxed);
}

int renderScaleActivePercent() {
  return renderScaleEnabled() ? renderScaleTarget() : 100;
}

bool renderScaleEnabled() {
  return gInstalled.load(std::memory_order_acquire);
}

}  // namespace wyvern::boost

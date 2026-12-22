#include "render_scale.hpp"
#include "../loader/metrics.hpp"
#include "../opt/game_frame.hpp"
#include "../loader/resolve.hpp"

#include "boost_log.hpp"
#include "game_sigs.hpp"
#include "render_scale_math.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <thread>

#ifdef __ANDROID__
#include <pl/memory/Hook.hpp>
#include <pl/memory/Signature.hpp>
#include <sys/uio.h>
#include <unistd.h>
#endif

namespace wyvern::boost {
namespace {

BilinearUpscaler gBilinearUpscaler;

std::atomic_bool gInstalled{false};
std::atomic_bool gDisabledByMismatch{false};
std::atomic<int> gTargetScale{100};
std::atomic<int> gAppliedScale{100};
std::atomic<int> gSharpening{kDefaultSharpening};

std::atomic<int32_t> gNativeW{0};
std::atomic<int32_t> gNativeH{0};
std::atomic<int32_t> gScaledW{0};
std::atomic<int32_t> gScaledH{0};

std::atomic<void *> gMinecraftGame{nullptr};
std::atomic_bool gRefreshPending{false};
std::atomic<int64_t> gLastRefreshMs{0};

#ifdef __ANDROID__

using namespace game;

std::atomic<ResizeLambdaRunFn> gResizeOrig{nullptr};
std::atomic<FrameBuilderEndFrameFn> gEndFrameOrig{nullptr};
// Hook chain rebuilds write through these pointers even after installation.
void *gResizeChain = nullptr, *gFrameChain = nullptr;
void *gResizeTarget = nullptr;
void *gEndFrameTarget = nullptr;
MinecraftGameRefreshSizeFn gRefreshSizeFn = nullptr;
void *gSetResolutionAddr = nullptr;
void *gSetRenderResolutionAddr = nullptr;

std::atomic<const void *> gValidatedFrameBuilder{nullptr};

int64_t steadyNowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

uintptr_t untag(const void *p) { return reinterpret_cast<uintptr_t>(p) & 0x00FFFFFFFFFFFFFFULL; }

bool readGameMemory(const void *address, void *out, size_t size) {
  if (!address || !out || size == 0) return false;
  iovec local{out, size};
  iovec remote{reinterpret_cast<void *>(untag(address)), size};
  return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(size);
}

bool writeGameMemory(void *address, const void *in, size_t size) {
  if (!address || !in || size == 0) return false;
  iovec local{const_cast<void *>(in), size};
  iovec remote{reinterpret_cast<void *>(untag(address)), size};
  return process_vm_writev(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(size);
}

void disableOnMismatch(const char *reason) {
  if (!gDisabledByMismatch.exchange(true, std::memory_order_acq_rel)) {
    gAppliedScale.store(100, std::memory_order_relaxed);
    // The game may already run at the scaled size. Without view adjustment that
    // shows a zoomed, cropped picture, so ask it to re-read the native size.
    gRefreshPending.store(true, std::memory_order_release);
    logError("renderScale: runtime mismatch (%s) — feature disabled, restoring native size", reason);
  }
}

bool verifyFrameBuilderVtable(const void *frameBuilder) {
  if (!frameBuilder) return false;
  if (gValidatedFrameBuilder.load(std::memory_order_acquire) == frameBuilder) {
    return true;
  }
  const char *vtable = nullptr;
  void *slotSetRes = nullptr;
  void *slotSetRenderRes = nullptr;
  if (!readGameMemory(frameBuilder, &vtable, sizeof(vtable)) || !vtable) {
    return false;
  }
  if (!readGameMemory(vtable + off::FrameBuilder_vtSetResolution, &slotSetRes, sizeof(slotSetRes)) ||
      !readGameMemory(vtable + off::FrameBuilder_vtSetRenderResolution, &slotSetRenderRes, sizeof(slotSetRenderRes))) {
    return false;
  }
  if (untag(slotSetRes) != untag(gSetResolutionAddr) ||
      untag(slotSetRenderRes) != untag(gSetRenderResolutionAddr)) {
    return false;
  }
  gValidatedFrameBuilder.store(frameBuilder, std::memory_order_release);
  return true;
}

bool adjustViewList(const uint8_t *frameData,
                    size_t beginOff,
                    size_t endOff,
                    int32_t nativeW,
                    int32_t nativeH,
                    int32_t scaledW,
                    int32_t scaledH,
                    bool preserveOutputResViews) {
  uint8_t *begin = nullptr;
  uint8_t *end = nullptr;
  if (!readGameMemory(frameData + beginOff, &begin, sizeof(begin)) ||
      !readGameMemory(frameData + endOff, &end, sizeof(end))) {
    return false;
  }
  if (begin == end) return true;
  if (!begin || !end || end < begin) return false;

  const size_t byteSpan = static_cast<size_t>(end - begin);
  if ((byteSpan % off::ViewDesc_stride) != 0) {
    return false;
  }
  const size_t count = byteSpan / off::ViewDesc_stride;
  if (count > off::kMaxViewsPerList) {
    return false;
  }

  for (size_t i = 0; i < count; ++i) {
    uint8_t *elem = begin + i * off::ViewDesc_stride;
    if (preserveOutputResViews) {
      uint8_t isOutputRes = 0;
      if (!readGameMemory(elem + off::ViewDesc_isOutputRes, &isOutputRes, sizeof(isOutputRes))) {
        return false;
      }
      if (isOutputRes != 0) {
        continue;
      }
    }
    float vp[4]{};
    if (!readGameMemory(elem + off::ViewDesc_viewport, vp, sizeof(vp))) {
      return false;
    }
    if (adjustViewportRect(vp, nativeW, nativeH, scaledW, scaledH)) {
      if (!writeGameMemory(elem + off::ViewDesc_viewport, vp, sizeof(vp))) {
        return false;
      }
    }
  }
  return true;
}

void resizeLambdaDetour(void *lambda) {
  ResizeLambdaRunFn orig = nullptr;
  while (!(orig = gResizeOrig.load(std::memory_order_acquire))) {
    std::this_thread::yield();
  }

  if (!gInstalled.load(std::memory_order_acquire) ||
      gDisabledByMismatch.load(std::memory_order_acquire) ||
      !lambda) {
    orig(lambda);
    return;
  }

  auto *base = static_cast<uint8_t *>(lambda);
  void *gamePtr = nullptr;
  int32_t origW = 0;
  int32_t origH = 0;
  if (!readGameMemory(base + off::ResizeLambda_game, &gamePtr, sizeof(gamePtr)) ||
      !readGameMemory(base + off::ResizeLambda_width, &origW, sizeof(origW)) ||
      !readGameMemory(base + off::ResizeLambda_height, &origH, sizeof(origH))) {
    disableOnMismatch("unreadable ResizeLambda fields");
    orig(lambda);
    return;
  }

  // Validate FrameBuilder vtable if already attached to MinecraftGame.
  if (gamePtr) {
    void *fb = nullptr;
    if (readGameMemory(static_cast<const uint8_t *>(gamePtr) + off::MinecraftGame_frameBuilder,
                       &fb, sizeof(fb)) && fb) {
      if (!verifyFrameBuilderVtable(fb)) {
        disableOnMismatch("FrameBuilder vtable +0xF8/+0x100 mismatch in ResizeLambdaRun");
        orig(lambda);
        return;
      }
    }
    gMinecraftGame.store(gamePtr, std::memory_order_release);
  }

  const int targetScale = gTargetScale.load(std::memory_order_relaxed);
  const ScaledDimensions scaled = computeScaledDimensions(origW, origH, targetScale);
  if (!scaled.valid) {
    // Non-standard or transient tiny surface (e.g. 0x0 during suspend): pass untouched.
    orig(lambda);
    return;
  }

  const int32_t prevNativeW = gNativeW.exchange(origW, std::memory_order_relaxed);
  const int32_t prevNativeH = gNativeH.exchange(origH, std::memory_order_relaxed);
  const int32_t prevScaledW = gScaledW.exchange(scaled.width, std::memory_order_relaxed);
  const int32_t prevScaledH = gScaledH.exchange(scaled.height, std::memory_order_relaxed);
  gAppliedScale.store(targetScale, std::memory_order_relaxed);

  const bool changed = (prevNativeW != origW || prevNativeH != origH ||
                        prevScaledW != scaled.width || prevScaledH != scaled.height);

  if (scaled.width != origW || scaled.height != origH) {
    if (!writeGameMemory(base + off::ResizeLambda_width, &scaled.width, sizeof(scaled.width)) ||
        !writeGameMemory(base + off::ResizeLambda_height, &scaled.height, sizeof(scaled.height))) {
      disableOnMismatch("failed writing scaled dimensions into ResizeLambda");
      orig(lambda);
      return;
    }
    if (changed) {
      logInfo("renderScale: applied %d%% (%dx%d -> %dx%d, upscaler=%s)",
              targetScale, origW, origH, scaled.width, scaled.height, gBilinearUpscaler.name());
    }
    orig(lambda);
    // Restore original capture values after call for hygiene.
    writeGameMemory(base + off::ResizeLambda_width, &origW, sizeof(origW));
    writeGameMemory(base + off::ResizeLambda_height, &origH, sizeof(origH));
    return;
  }

  if (changed) {
    logInfo("renderScale: native 100%% (%dx%d)", origW, origH);
  }
  orig(lambda);
}

void applyPendingRefresh() {
  // Apply pending adaptive scale refresh safely from the game's frame-builder thread.
  if (gRefreshPending.load(std::memory_order_acquire) && gRefreshSizeFn) {
    void *gamePtr = gMinecraftGame.load(std::memory_order_acquire);
    const int64_t now = steadyNowMs();
    const int64_t last = gLastRefreshMs.load(std::memory_order_relaxed);
    if (gamePtr && (now - last) >= 500) {
      if (gRefreshPending.exchange(false, std::memory_order_acq_rel)) {
        gLastRefreshMs.store(now, std::memory_order_relaxed);
        gRefreshSizeFn(gamePtr);
      }
    }
  }
}

void frameBuilderEndFrameDetour(void *frameBuilder, void *frameData) {
  metrics::mainFrame();
  opt::gameFrame.fetch_add(1, std::memory_order_relaxed);
  FrameBuilderEndFrameFn orig = nullptr;
  while (!(orig = gEndFrameOrig.load(std::memory_order_acquire))) {
    std::this_thread::yield();
  }

  if (!gInstalled.load(std::memory_order_acquire) ||
      gDisabledByMismatch.load(std::memory_order_acquire) ||
      !frameBuilder || !frameData) {
    orig(frameBuilder, frameData);
    applyPendingRefresh();
    return;
  }

  if (!verifyFrameBuilderVtable(frameBuilder)) {
    disableOnMismatch("FrameBuilder vtable +0xF8/+0x100 mismatch in endFrame");
    orig(frameBuilder, frameData);
    applyPendingRefresh();
    return;
  }

  const int32_t nativeW = gNativeW.load(std::memory_order_relaxed);
  const int32_t nativeH = gNativeH.load(std::memory_order_relaxed);
  const int32_t scaledW = gScaledW.load(std::memory_order_relaxed);
  const int32_t scaledH = gScaledH.load(std::memory_order_relaxed);

  if (nativeW >= kMinValidSurfaceDim && nativeH >= kMinValidSurfaceDim &&
      scaledW >= kMinScaledShortSide && scaledH >= kMinScaledShortSide &&
      (scaledW != nativeW || scaledH != nativeH)) {
    // Check whether FrameBuilder has a distinct native output size vs scaled scene size
    // (true when built-in upscaler / deferred UI pass is active).
    uint16_t outW = 0, outH = 0, scnW = 0, scnH = 0;
    const auto *fbBytes = static_cast<const uint8_t *>(frameBuilder);
    bool preserveOutputResViews = false;
    if (readGameMemory(fbBytes + off::FrameBuilder_outputWidth, &outW, sizeof(outW)) &&
        readGameMemory(fbBytes + off::FrameBuilder_outputHeight, &outH, sizeof(outH)) &&
        readGameMemory(fbBytes + off::FrameBuilder_sceneWidth, &scnW, sizeof(scnW)) &&
        readGameMemory(fbBytes + off::FrameBuilder_sceneHeight, &scnH, sizeof(scnH))) {
      preserveOutputResViews =
          (outW == nativeW && outH == nativeH && scnW == scaledW && scnH == scaledH);
    }

    const auto *fdBytes = static_cast<const uint8_t *>(frameData);
    const bool ok1 = adjustViewList(fdBytes, off::FrameData_views1Begin, off::FrameData_views1End,
                                    nativeW, nativeH, scaledW, scaledH, preserveOutputResViews);
    const bool ok2 = adjustViewList(fdBytes, off::FrameData_views2Begin, off::FrameData_views2End,
                                    nativeW, nativeH, scaledW, scaledH, false);
    if (!ok1 || !ok2) {
      disableOnMismatch("FrameData view list stride/bounds mismatch");
      orig(frameBuilder, frameData);
      applyPendingRefresh();
      return;
    }

    UpscaleFrameDesc desc{};
    desc.inputWidth = scaledW;
    desc.inputHeight = scaledH;
    desc.outputWidth = nativeW;
    desc.outputHeight = nativeH;
    const int sharp = gSharpening.load(std::memory_order_relaxed);
    desc.edgeSharpness = sharpeningToEdgeSharpness(sharp);
    desc.sharpness = sharpeningToStrength(sharp);
    gBilinearUpscaler.dispatch(desc);
  }

  orig(frameBuilder, frameData);

  applyPendingRefresh();
}

std::string maskFirst16(const char *sig) {
  std::string masked;
  size_t token = 0;
  for (std::string_view rest = sig; !rest.empty(); ++token) {
    const size_t space = rest.find(' ');
    masked += (token ? " " : "") + std::string(token < 16 ? "?" : rest.substr(0, space));
    rest = (space == std::string_view::npos) ? std::string_view{} : rest.substr(space + 1);
  }
  return masked;
}

#endif  // __ANDROID__

}  // namespace

bool renderScaleInstall(int initialScalePercent) {
  const int target = initialScalePercent == 0 ? 100 : std::clamp(initialScalePercent, 50, 100);
  gTargetScale.store(target, std::memory_order_relaxed);
  gDisabledByMismatch.store(false, std::memory_order_release);

#ifndef __ANDROID__
  return false;
#else
  if (gInstalled.load(std::memory_order_acquire)) {
    return true;
  }

  // Re-read only the ELF notes. Renderer entry points may already be hooked.
  const auto image = identifyGame();
  if (!image.build) {
    logWarn("renderScale: unsupported game build, hooks disabled");
    return false;
  }
  const auto &build = *image.build;
  if (initialScalePercent == 0) {
    const auto address = pl::memory::resolveSignature(sig::FrameBuilderEndFrame, "libminecraftpe.so");
    auto &original = gFrameChain;
    if (address != image.base + build.endFrame) return false;
    auto *target = reinterpret_cast<void *>(address);
    if (pl::memory::hook(target, reinterpret_cast<void *>(&frameBuilderEndFrameDetour), &original) || !original)
      return false;
    gEndFrameOrig.store(reinterpret_cast<FrameBuilderEndFrameFn>(original), std::memory_order_release);
    gEndFrameTarget = target;
    return true;
  }

  struct Want {
    const char *name;
    const char *sig;
    void **out;
    uintptr_t expected;
    bool allowTail16;
  };
  void *resizeAddr = nullptr;
  void *endFrameAddr = nullptr;
  void *refreshAddr = nullptr;
  void *setResAddr = nullptr;
  void *setRenderResAddr = nullptr;

  const Want wants[] = {
      {"ResizeLambdaRun", sig::ResizeLambdaRun, &resizeAddr, build.resize, true},
      {"FrameBuilderEndFrame", sig::FrameBuilderEndFrame, &endFrameAddr, build.endFrame, true},
      {"MinecraftGameRefreshSize", sig::MinecraftGameRefreshSize, &refreshAddr, build.refresh, false},
      {"FrameBuilderSetResolution", sig::FrameBuilderSetResolution, &setResAddr, build.setResolution, false},
      {"FrameBuilderSetRenderResolution", sig::FrameBuilderSetRenderResolution, &setRenderResAddr, build.setRenderResolution, false},
  };

  // The batch resolver returns a preloader-owned STL container across the DSO boundary.
  for (const auto &w : wants) {
    auto address = pl::memory::resolveSignature(w.sig, "libminecraftpe.so");
    if (!address && w.allowTail16) {
      address = pl::memory::resolveSignature(maskFirst16(w.sig), "libminecraftpe.so");
      if (address) logInfo("renderScale: %s already hooked by another mod, chaining via tail16", w.name);
    }
    if (address != image.base + w.expected) {
      logWarn("renderScale: signature '%s' missing or at unexpected RVA — render scale disabled", w.name);
      return false;
    }
    *w.out = reinterpret_cast<void *>(address);
    logInfo("renderScale: resolved %s @ 0x%llx", w.name, static_cast<unsigned long long>(address));
  }

  gRefreshSizeFn = reinterpret_cast<MinecraftGameRefreshSizeFn>(refreshAddr);
  gSetResolutionAddr = setResAddr;
  gSetRenderResolutionAddr = setRenderResAddr;

  auto &origResize = gResizeChain;
  if (pl::memory::hook(resizeAddr, reinterpret_cast<void *>(&resizeLambdaDetour), &origResize) != 0 ||
      !origResize) {
    logError("renderScale: failed to hook ResizeLambdaRun — render scale disabled");
    return false;
  }
  gResizeOrig.store(reinterpret_cast<ResizeLambdaRunFn>(origResize), std::memory_order_release);
  gResizeTarget = resizeAddr;

  auto &origEndFrame = gFrameChain;
  if (pl::memory::hook(endFrameAddr, reinterpret_cast<void *>(&frameBuilderEndFrameDetour), &origEndFrame) != 0 ||
      !origEndFrame) {
    pl::memory::unhook(gResizeTarget, reinterpret_cast<void *>(&resizeLambdaDetour));
    gResizeTarget = nullptr;
    gResizeOrig.store(nullptr, std::memory_order_release);
    logError("renderScale: failed to hook FrameBuilderEndFrame — render scale disabled");
    return false;
  }
  gEndFrameOrig.store(reinterpret_cast<FrameBuilderEndFrameFn>(origEndFrame), std::memory_order_release);
  gEndFrameTarget = endFrameAddr;

  gBilinearUpscaler.init();
  gInstalled.store(true, std::memory_order_release);
  // Launch starts at native 100%: never force a resize unless target < 100.
  gRefreshPending.store(gTargetScale.load(std::memory_order_relaxed) != 100, std::memory_order_release);
  logInfo("renderScale: active (target=%d%%, upscaler=%s)", gTargetScale.load(), gBilinearUpscaler.name());
  return true;
#endif
}

void renderScaleShutdown() {
  gInstalled.store(false, std::memory_order_release);
  gRefreshPending.store(false, std::memory_order_release);
  gTargetScale.store(100, std::memory_order_relaxed);
  gAppliedScale.store(100, std::memory_order_relaxed);
#ifdef __ANDROID__
  if (gEndFrameTarget) {
    pl::memory::unhook(gEndFrameTarget, reinterpret_cast<void *>(&frameBuilderEndFrameDetour));
    gEndFrameTarget = nullptr;
  }
  if (gResizeTarget) {
    pl::memory::unhook(gResizeTarget, reinterpret_cast<void *>(&resizeLambdaDetour));
    gResizeTarget = nullptr;
  }
  gBilinearUpscaler.shutdown();
#endif
}

void renderScaleSetTarget(int scalePercent) {
  const int clamped = std::clamp(scalePercent, 50, 100);
  const int prev = gTargetScale.exchange(clamped, std::memory_order_acq_rel);
  if (prev != clamped && renderScaleEnabled()) {
    gRefreshPending.store(true, std::memory_order_release);
  }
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
  if (!renderScaleEnabled()) return 100;
  const int applied = gAppliedScale.load(std::memory_order_relaxed);
  return applied > 0 ? applied : gTargetScale.load(std::memory_order_relaxed);
}

bool renderScaleEnabled() {
  return gInstalled.load(std::memory_order_acquire) &&
         !gDisabledByMismatch.load(std::memory_order_acquire);
}

IUpscaler &renderScaleUpscaler() {
  return gBilinearUpscaler;
}

}  // namespace wyvern::boost

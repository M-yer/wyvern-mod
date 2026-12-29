#include "proxy/proxy.hpp"

#include "adapter/gl_recovery.hpp"
#include "adapter/vk_adapter.hpp"
#include "loader/log.hpp"
#include "loader/status.hpp"
#include "loader/metrics.hpp"
#include "turbo/gl.hpp"
#include "boost/android_perf.hpp"
#include "proxy/frame_probe.hpp"
#include "proxy/proxy_stats.hpp"
#include "proxy/thunk_table.hpp"

#include <pl/memory/Hook.hpp>

#include <atomic>
#include <cinttypes>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <mutex>

extern "C" {
// Defined in src/proxy/thunks.S (.data.rel.ro, hidden).
extern void *const wyvern_thunk_table[wyvern::kRendererSlotCount];

// Invoked by wyvern_thunk_common on every virtual call through the proxy vtable.
void *wyvern_proxy_dispatch(uint32_t slot, const wyvern::CallArgs *args);
}

namespace wyvern {
namespace {

using FactoryFn = void *(*)(const void *init);
using DestroyFn = void (*)();
using DeletingDtorFn = void (*)(void *self);

constexpr int64_t kReportIntervalNs = 1'000'000'000LL;

struct RuntimeState {
  std::mutex lifecycleMutex;
  Targets targets{};
  Config config{};
  std::filesystem::path dataDir;
  FrameOffsetTable frameOffsets{};

  // The preloader retains these addresses for the lifetime of each hook.
  pl::memory::FuncPtr factoryChain{}, destroyChain{};
  pl::memory::HookHandle factoryHook;
  pl::memory::HookHandle destroyHook;

  ProxyVtableLayout proxyVtable{};
  std::atomic<void *const *> realVtable{nullptr};
  std::atomic<void *> proxiedRenderer{nullptr};
  std::atomic<void *> vulkanRenderer{nullptr};

  ProxyStats stats;
};

RuntimeState gState;

int64_t monotonicNs() noexcept {
  timespec ts{};
#ifdef CLOCK_MONOTONIC_COARSE
  clock_gettime(CLOCK_MONOTONIC_COARSE, &ts);
#else
  clock_gettime(CLOCK_MONOTONIC, &ts);
#endif
  return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000LL + ts.tv_nsec;
}

void logPeriodSummary(const PeriodSnapshot &snap) {
  const std::string line = ProxyStats::formatSnapshot(snap);
  logInfo("%s", line.c_str());
  logFlush();
}

void restoreProxiedRendererLocked(const char *reason) {
  void *renderer = gState.proxiedRenderer.exchange(nullptr, std::memory_order_acq_rel);
  void *const *realVt = gState.realVtable.load(std::memory_order_acquire);
  if (!renderer || !realVt) return;

  if (readObjectVptr(renderer) == gState.proxyVtable.vptr()) {
    writeObjectVptr(renderer, realVt);
    logInfo("restored stock GL vptr on %p (%s)", renderer, reason);
  } else {
    logWarn("renderer %p vptr changed before restore (%s)", renderer, reason);
  }

  PeriodSnapshot snap{};
  gState.stats.drainNow(monotonicNs(), snap);
  if (snap.totalCalls > 0) {
    logPeriodSummary(snap);
  }
}

namespace rd = abi::rd_1_26_70;

void measuredSubmit(rd::RendererContextI *self, rd::Frame *frame, rd::ClearQuad &clear, rd::TextVideoMemBlitter &text) {
  const auto submit = reinterpret_cast<decltype(&measuredSubmit)>(gState.realVtable.load()[kSubmitSlot]);
  turbo::begin(gState.config, frame);
  {
    metrics::Submit timing;
    submit(self, frame, clear, text);
  }
  turbo::end();
}

void measuredFlip(rd::RendererContextI *self) {
  const auto flip = reinterpret_cast<decltype(&measuredFlip)>(gState.realVtable.load()[kFlipSlot]);
  turbo::pollFence();
  flip(self);
  turbo::pollFence();
  if (gState.config.renderer == RendererMode::GlTurbo) boost::paceTurbo();
  metrics::present();
}

void *factoryDetour(const void *init) {
  // The preloader rewrites the slot whenever any mod hooks or unhooks this function; never cache it.
  auto orig = reinterpret_cast<FactoryFn>(__atomic_load_n(&gState.factoryChain, __ATOMIC_ACQUIRE));
  if (!orig) {
    logError("factoryDetour invoked without original factory pointer");
    return nullptr;
  }

  status::setMode(RendererMode::Gl);
  RendererMode mode = gState.config.renderer;
  logInfo("GL factory called (init=%p, mode=%s)", init, rendererModeName(mode));

  if ((mode == RendererMode::Vulkan || mode == RendererMode::VulkanClear) &&
      adapter::VulkanGuard(gState.dataDir).blocked()) {
    logError("Vulkan is off after a failure; using OpenGL (\"Try Vulkan again\" in the mod menu, then restart)");
    mode = RendererMode::Gl;
  }

  if (mode == RendererMode::Vulkan || mode == RendererMode::VulkanClear) {
    void *vkRenderer = wyvern::adapter::createVulkanAdapter(
        gState.targets, gState.config, gState.dataDir, init);
    if (vkRenderer) {
      std::lock_guard lock(gState.lifecycleMutex);
      gState.vulkanRenderer.store(vkRenderer, std::memory_order_release);
      logInfo("Vulkan adapter active (%s) renderer=%p", rendererModeName(mode), vkRenderer);
      return vkRenderer;
    }
    if (gState.config.strictVulkan && mode == RendererMode::Vulkan) {
      logError("Strict Vulkan initialization failed, returning renderer creation failure");
      logFlush();
      return nullptr;
    }
    logWarn("Vulkan adapter init failed; falling back cleanly to stock GL");
    mode = RendererMode::Gl;
  }

  // Stock GL under a Vulkan config has no frame counter: let safe mode clear its marker on uptime instead,
  // or every fallback launch would look like a crash.
  if (mode == RendererMode::Gl && gState.config.renderer != RendererMode::Gl)
    status::frameSource.store(false, std::memory_order_relaxed);

  void *renderer = orig(init);
  if (!renderer) {
    logWarn("stock GL factory returned null");
    return nullptr;
  }

  if (mode == RendererMode::Gl && !gState.config.measure) {
    logInfo("mode=gl; returning stock GL renderer=%p untouched", renderer);
    return renderer;
  }

  // Only Proxy traces every slot. GL measurement wraps just submit, flip and suspend.
  std::lock_guard lock(gState.lifecycleMutex);
  void *const *realVt = readObjectVptr(renderer);
  const auto expectedVt = reinterpret_cast<void *const *>(gState.targets.base + gState.targets.build->glTable);
  const VtableValidation check{
      .expectedFlip = reinterpret_cast<void *>(gState.targets.base + gState.targets.build->flip),
      .expectedSubmit = reinterpret_cast<void *>(gState.targets.base + gState.targets.build->submit),
  };

  if (realVt != expectedVt) {
    logError("unexpected GL vptr=%p (expected %p); leaving stock GL untouched",
             static_cast<const void *>(realVt), static_cast<const void *>(expectedVt));
    return renderer;
  }

  if (!buildProxyVtable(gState.proxyVtable, realVt, wyvern_thunk_table,
                        kRendererSlotCount, check)) {
    logError("proxy vtable validation failed (flip=%p submit=%p); leaving stock GL untouched",
             realVt[kFlipSlot], realVt[kSubmitSlot]);
    return renderer;
  }

  if (mode != RendererMode::Proxy) {
    for (size_t i = 0; i < kRendererSlotCount; ++i)
      if (i != kSubmitSlot && i != kFlipSlot && i != 9 && i > 1) gState.proxyVtable.slots[i] = realVt[i];
  }
  gState.stats.reset(gState.config.logFirstCallsPerSlot,
                     gState.frameOffsets.enabled, monotonicNs());
  gState.realVtable.store(realVt, std::memory_order_release);
  writeObjectVptr(renderer, gState.proxyVtable.vptr());
  gState.proxiedRenderer.store(renderer, std::memory_order_release);

  status::setMode(mode);
  logInfo("GL dispatch active on renderer=%p (realVt=%p -> proxyVt=%p, slots=%zu, firstN=%u, itemProbe=%s)",
          renderer, static_cast<const void *>(realVt),
          static_cast<const void *>(gState.proxyVtable.vptr()),
          kRendererSlotCount, gState.config.logFirstCallsPerSlot,
          gState.frameOffsets.enabled ? "on" : "off");
  logFlush();
  return renderer;
}

void destroyDetour() {
  {
    std::lock_guard lock(gState.lifecycleMutex);
    void *vkRenderer = gState.vulkanRenderer.exchange(nullptr, std::memory_order_acq_rel);
    if (vkRenderer) {
      logInfo("destroying Vulkan adapter renderer=%p", vkRenderer);
      wyvern::adapter::destroyVulkanAdapter(vkRenderer);
      logFlush();
      return;
    }

    turbo::release();
    restoreProxiedRendererLocked("destroy");
  }

  auto orig = reinterpret_cast<DestroyFn>(__atomic_load_n(&gState.destroyChain, __ATOMIC_ACQUIRE));
  if (orig) {
    orig();
  }
}

}  // namespace

bool installProxyHooks(const Targets &targets,
                       const Config &config,
                       const std::filesystem::path &dataDir) {
  std::lock_guard lock(gState.lifecycleMutex);
  gState.targets = targets;
  gState.config = config;
  gState.dataDir = dataDir;
  gState.frameOffsets = makeFrameOffsetTable(config.readFrameItemCount);

  if (config.renderer == RendererMode::Gl && !config.measure) {
    logInfo("renderer=gl configured; skipping factory/destroy hooks");
    return true;
  }

  auto &factoryOrig = gState.factoryChain;
  auto &destroyOrig = gState.destroyChain;

  gState.factoryHook = pl::memory::HookHandle(
      targets.factory, reinterpret_cast<pl::memory::FuncPtr>(&factoryDetour),
      &factoryOrig, pl::memory::HookPriority::Normal);
  if (!gState.factoryHook.installed() || !factoryOrig) {
    logError("failed to hook GL factory at %p", targets.factory);
    gState.factoryHook.reset();
    return false;
  }

  gState.destroyHook = pl::memory::HookHandle(
      targets.destroy, reinterpret_cast<pl::memory::FuncPtr>(&destroyDetour),
      &destroyOrig, pl::memory::HookPriority::Normal);
  if (!gState.destroyHook.installed() || !destroyOrig) {
    logError("failed to hook GL destroy at %p; rolling back factory hook", targets.destroy);
    gState.destroyHook.reset();
    gState.factoryHook.reset();
    factoryOrig = nullptr;
    return false;
  }

  if (config.renderer == RendererMode::GlTurbo) turbo::install(targets, config);
  // Plain gl + measure installs hooks but its flip is not counted (Boost's eglSwap counts it).
  if (config.renderer != RendererMode::Gl) status::frameSource.store(true, std::memory_order_relaxed);
  logInfo("hooks installed: factory=%p destroy=%p (base=%#" PRIxPTR ", mode=%s)",
          targets.factory, targets.destroy, targets.base, rendererModeName(config.renderer));
  logFlush();
  return true;
}

void uninstallProxyHooks() {
  std::lock_guard lock(gState.lifecycleMutex);
  restoreProxiedRendererLocked("uninstall");
  turbo::uninstall();
  gState.destroyHook.reset();
  gState.factoryHook.reset();
  gState.destroyChain = gState.factoryChain = nullptr;
}

}  // namespace wyvern

extern "C" void *wyvern_proxy_dispatch(uint32_t slot, const wyvern::CallArgs *args) {
  using namespace wyvern;
  void *const *realVt = gState.realVtable.load(std::memory_order_acquire);
  if (!realVt || slot >= kRendererSlotCount) {
    return nullptr;
  }

  // If a destructor slot is invoked directly while proxied, restore the stock vptr first.
  if ((slot == 0 || slot == 1) && args && args->x[0] != 0) {
    void *self = reinterpret_cast<void *>(args->x[0]);
    if (gState.proxiedRenderer.compare_exchange_strong(self, nullptr, std::memory_order_acq_rel)) {
      writeObjectVptr(self, realVt);
    }
  }

  if (slot == 9 || slot <= 1) turbo::release();
  void *target = realVt[slot];
  if (gState.config.measure || gState.config.renderer == RendererMode::GlTurbo) {
    if (slot == kSubmitSlot) target = reinterpret_cast<void *>(&measuredSubmit);
    if (slot == kFlipSlot) target = reinterpret_cast<void *>(&measuredFlip);
  }
  if (gState.config.renderer != RendererMode::Proxy) {
    if (slot == kFlipSlot && gState.config.renderer == RendererMode::GlTurbo) ++status::frames;
    return target;
  }

  std::optional<uint32_t> renderItems;
  if (slot == kFlipSlot) status::frames.fetch_add(1, std::memory_order_relaxed);
  if (slot == kSubmitSlot && args && gState.frameOffsets.enabled) {
    renderItems = tryReadFrameRenderItemCount(
        gState.frameOffsets, reinterpret_cast<const void *>(args->x[1]));
  }

  const uint64_t firstSeq = gState.stats.recordCall(slot, renderItems);
  if (firstSeq != 0 && args) {
    const char *label = slotLabel(slot);
    if (label) {
      logInfo("slot %u (%s) #%llu: self=%#" PRIx64 " x1=%#" PRIx64 " x2=%#" PRIx64 " x3=%#" PRIx64,
              slot, label, static_cast<unsigned long long>(firstSeq),
              args->x[0], args->x[1], args->x[2], args->x[3]);
    } else {
      logInfo("slot %u #%llu: self=%#" PRIx64 " x1=%#" PRIx64 " x2=%#" PRIx64 " x3=%#" PRIx64,
              slot, static_cast<unsigned long long>(firstSeq),
              args->x[0], args->x[1], args->x[2], args->x[3]);
    }
  }

  if (gState.stats.shouldCheckClock(slot)) {
    PeriodSnapshot snap{};
    if (gState.stats.tryTakePeriod(monotonicNs(), kReportIntervalNs, snap)) {
      logPeriodSummary(snap);
    }
  }

  return target;
}

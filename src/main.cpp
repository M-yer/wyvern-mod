#include "adapter/gl_recovery.hpp"
#include "adapter/vk_adapter.hpp"
#include "loader/config.hpp"
#include "loader/fps_overlay.hpp"
#include "loader/log.hpp"
#include "loader/material_loader.hpp"
#include "loader/resolve.hpp"
#include "proxy/proxy.hpp"
#include "wyvern_boost.h"
#include "loader/metrics.hpp"
#include "menu.hpp"
#include "opt/game_opt.hpp"
#include "safemode.hpp"

#include <pl/Mod.hpp>

#include <cinttypes>
#include <dlfcn.h>
#include <filesystem>
#include <string>

namespace wyvern {
namespace {

std::filesystem::path resolveDataDir(const pl::mod::ModContext &ctx) {
  if (!ctx.modRootPath().empty()) {
    return std::filesystem::path(ctx.modRootPath().c_str()) / "data";
  }
  Dl_info info{};
  if (dladdr(reinterpret_cast<const void *>(&PLGetModRegistration), &info) && info.dli_fname) {
    return std::filesystem::path(info.dli_fname).parent_path() / "data";
  }
  return {};
}

class Mod {
public:
  static Mod &instance() {
    static Mod mod;
    return mod;
  }

  bool load(pl::mod::ModContext &ctx) {
    status::reset();
    mDataDir = resolveDataDir(ctx);
    logInit(mDataDir.empty() ? std::filesystem::path{} : (mDataDir / "wyvern.log"));
    logInfo("Wyvern %s loaded (built %s %s, dataDir=%s)",
            ctx.info().version.c_str(), __DATE__, __TIME__,
            mDataDir.empty() ? "<none>" : mDataDir.c_str());

    std::string cfgWarning;
    if (!mDataDir.empty()) {
      mConfigPath = mDataDir.parent_path() / "config" / "config.json";
    }
    mConfig = loadSettings(mConfigPath, mDataDir, cfgWarning);
    if (!cfgWarning.empty()) {
      logWarn("config: %s", cfgWarning.c_str());
    }
    adapter::VulkanGuard::build = __DATE__ " " __TIME__;
    mSafeMode = safeModeOnLoad(mConfig, mConfigPath, mDataDir);
    if (mSafeMode.active) {
      logWarn("SAFE MODE active: %s (restore=%s)",
              mSafeMode.reason.c_str(), mSafeMode.canRestore ? "available" : "unavailable");
    }
    logConfig(mConfig);
    logFlush();
    return true;
  }

  bool enable(pl::mod::ModContext &ctx) {
    metrics::reset(mConfig.measure);
    fps_overlay::resetCounter();
    fps_overlay::setEnabled(mConfig.showFps);
    const bool menuReady = mMenu.start(ctx.id(), mConfig, mConfigPath, mDataDir, mSafeMode);
    if (!menuReady) logWarn("Mod Menu V2 unavailable. Continuing with startup settings.");
    const Targets targets = resolve();
    switch (targets.status) {
      case ResolveStatus::LibNotFound:
        clearLaunchMarker(mDataDir);
        logError("libminecraftpe.so not loaded; Wyvern staying inactive");
        return true;
      case ResolveStatus::BuildIdMismatch:
        clearLaunchMarker(mDataDir);
        logError("unsupported libminecraftpe.so GNU build ID (expected 1.26.70.3 or 1.26.71.1); Wyvern staying inactive");
        return true;
      case ResolveStatus::SigMismatch:
        clearLaunchMarker(mDataDir);
        logError("signature verification failed (factories=%u @ %#" PRIxPTR
                 ", destroys=%u @ %#" PRIxPTR "); Wyvern staying inactive",
                 targets.matches.factories, targets.matches.factory,
                 targets.matches.destroys, targets.matches.destroy);
        return true;
      case ResolveStatus::Ok:
        logInfo("verified Minecraft %s", targets.build->version);
        break;
    }

    logInfo("measure=%d showFps=%d cap=%s heat=%d upscale=%d foveation=%d invalidate=%d",
            mConfig.measure, mConfig.showFps, mConfig.turboCap.c_str(), mConfig.turboHeat, mConfig.turboUpscale,
            mConfig.turboFoveation, mConfig.turboInvalidate);
    if (mConfig.renderer == RendererMode::Vulkan || mConfig.renderer == RendererMode::VulkanClear)
      adapter::probeDisplayRate(ctx.javaVm());
    // Install renderer hooks before the Boost thread starts hooking, never concurrently.
    materials::installHooks(mConfig, mDataDir);
    if (!installProxyHooks(targets, mConfig, mDataDir)) {
      logError("hook installation failed; stock GL remains active");
    }
    opt::installHooks(targets, mConfig);
    startPerformance(mDataDir.empty() ? nullptr : mDataDir.c_str(), mConfig, ctx.javaVm());

    const Config activeCfg = mConfig;
    const auto cfgPath = mConfigPath;
    const auto dataDir = mDataDir;
    mWatchdog.start(
        activeCfg,
        [] { return status::frames.load(std::memory_order_relaxed); },
        [dataDir] {
          if (clearLaunchMarker(dataDir)) {
            logInfo("safemode: launch healthy (120 frames, or 30 s alive without a frame counter); cleared launch marker");
            logFlush();
          }
        },
        [this, activeCfg, cfgPath, dataDir](const std::string &reason) {
          logError("safemode watchdog: %s; disabling active features at runtime", reason.c_str());
          logFlush();
          // Keep the Vulkan factory and destroy hooks installed during recovery.
          if (activeCfg.renderer != RendererMode::Vulkan) uninstallProxyHooks();
          materials::disableRuntime();
          opt::uninstallHooks();
          wyvern_boost_shutdown();
          fps_overlay::setEnabled(false);
          metrics::reset(false);
          const auto curMode = status::active.load(std::memory_order_relaxed);
          if (curMode != RendererMode::Vulkan && curMode != RendererMode::VulkanClear) {
            status::setMode(RendererMode::Gl);
          }
          status::setError(("Watchdog disabled features: " + reason).c_str());
          Config resetCfg = activeCfg;
          const auto state = safeModeOnWatchdog(resetCfg, cfgPath, dataDir, reason);
          mMenu.notifySafeMode(state, resetCfg);
        },
        std::chrono::milliseconds(500), kSafeModeClearFrames, kWatchdogTimeoutMs,
        [] { return status::frameSource.load(std::memory_order_relaxed); });
    return true;
  }

  bool disable(pl::mod::ModContext &) {
    stop();
    logInfo("Wyvern disabled");
    logFlush();
    return true;
  }

  bool unload(pl::mod::ModContext &) {
    stop();
    logInfo("Wyvern unloaded");
    logShutdown();
    return true;
  }

private:
  void stop() {
    mWatchdog.stop();
    mMenu.stop();
    materials::uninstallHooks();
    opt::uninstallHooks();
    uninstallProxyHooks();
    wyvern_boost_shutdown();
    fps_overlay::setEnabled(false);
    metrics::reset(false);
  }

  Menu mMenu;
  SafeModeState mSafeMode{};
  SafeModeWatchdog mWatchdog;
  std::filesystem::path mDataDir;
  std::filesystem::path mConfigPath;
  Config mConfig{};
};

}  // namespace
}  // namespace wyvern

PL_REGISTER_MOD(wyvern::Mod, wyvern::Mod::instance())

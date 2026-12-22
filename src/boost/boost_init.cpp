#include "wyvern_boost.h"
#include "../loader/log.hpp"

#include "android_perf.hpp"
#include "boost_config.hpp"
#include "boost_log.hpp"
#include "render_scale.hpp"

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <thread>

namespace wyvern::boost {
namespace {

std::atomic_bool gInitialized{false};
std::thread gInitThread;

void ensureDefaultConfigExists(const std::filesystem::path &path, const BoostConfig &defaults) {
  if (path.empty()) return;
  std::error_code ec;
  if (std::filesystem::exists(path, ec)) return;
  if (path.has_parent_path()) {
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) return;
  }
  std::ofstream out(path);
  if (out.is_open()) {
    out << serializeBoostConfigJson(defaults);
  }
}

void initWorker(std::string configDir, Config settings, void *vm) {
  const std::filesystem::path cfgPath = resolveBoostConfigPath(configDir);
  std::string warning;
  BoostConfig cfg = loadBoostConfigFile(cfgPath, &warning);

  // Create default data/boost.json on first run so the user can edit it easily.
  if (settings.boostEnabled) ensureDefaultConfigExists(cfgPath, cfg);
  const bool turbo = settings.renderer == RendererMode::GlTurbo;
  if (!settings.boostEnabled) {
    cfg.adpf = cfg.adaptive = false;
    cfg.fpsCap = 0;
  }
  if (turbo) {
    cfg.fpsCap = settings.turboCap == "display" ? -1 : std::atoi(settings.turboCap.c_str());
    cfg.adaptive = settings.turboHeat;
    cfg.turbo = true;
  } else {
    // Boost may stay on, but must never change resolution on its own.
    cfg.adaptive = false;
  }
  cfg.vulkan = settings.renderer == RendererMode::Vulkan || settings.renderer == RendererMode::VulkanClear;
  cfg.directory = configDir;
  cfg.javaVm = vm;

  // Game ALWAYS launches at native 100%; saved renderScale only takes effect when moved live in the menu.
  cfg.renderScale = kMaxAllowedRenderScale;
  cfg.minScale = std::min(cfg.minScale, cfg.renderScale);
  renderScaleSetSharpening(settings.sharpening);
  if (!warning.empty()) {
    logWarn("config: %s", warning.c_str());
  }
  logInfo("init: config=%s launchScale=%d%% savedScale=%d%% sharpening=%d%% adaptive=%s minScale=%d%% fpsCap=%d adpf=%s",
          cfgPath.empty() ? "<defaults>" : cfgPath.c_str(),
          cfg.renderScale,
          settings.renderScale,
          settings.sharpening,
          cfg.adaptive ? "on" : "off",
          cfg.minScale,
          cfg.fpsCap,
          cfg.adpf ? "on" : "off");

  bool scaled = !turbo && settings.boostEnabled && renderScaleInstall(kMaxAllowedRenderScale);
  if (!scaled && settings.measure && !renderScaleInstall(0))
    wyvern::logWarn("FrameBuilder timing unavailable");
  androidPerfStart(cfg);
}

}  // namespace
}  // namespace wyvern::boost

extern "C" void wyvern_boost_init(const char *configDir, int renderScale) {
  wyvern::Config cfg;
  cfg.renderScale = renderScale;
  startPerformance(configDir, cfg);
}

void startPerformance(const char *configDir, const wyvern::Config &settings, void *vm) {
  if (wyvern::boost::gInitialized.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  std::string dir = configDir ? std::string(configDir) : std::string();
#ifdef __ANDROID__
  // Run hook installation and thermal thread setup asynchronously so mod startup never blocks.
  wyvern::boost::gInitThread = std::thread(wyvern::boost::initWorker, std::move(dir), settings, vm);
#else
  wyvern::boost::initWorker(std::move(dir), settings, vm);
#endif
}

extern "C" void wyvern_boost_shutdown(void) {
  if (!wyvern::boost::gInitialized.exchange(false, std::memory_order_acq_rel)) {
    return;
  }
  if (wyvern::boost::gInitThread.joinable()) wyvern::boost::gInitThread.join();
  wyvern::boost::androidPerfShutdown();
  wyvern::boost::renderScaleShutdown();
}

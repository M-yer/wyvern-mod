#include "menu.hpp"
#include "boost/render_scale.hpp"
#include "loader/fps_overlay.hpp"
#include "loader/metrics.hpp"
#include "loader/log.hpp"
#include <pl/ModMenu.hpp>

#include <cassert>
#include <fstream>
#include <iostream>

namespace fs = std::filesystem;
using namespace wyvern;

#ifdef NO_MENU
int main() {
  Menu menu;
  assert(!menu.start("Wyvern", {}, {}, {}));
  menu.stop();
  std::cout << "[PASS] No V2 API\n";
}
#else
namespace {
pl::modmenu::ModuleInfo module;
std::mutex bridge;
std::condition_variable updated;
std::string schema;
bool reject = false;

std::string waitFor(const std::string &text) {
  std::unique_lock lock(bridge);
  assert(updated.wait_for(lock, std::chrono::seconds(5), [&] { return schema.find(text) != std::string::npos; }));
  return schema;
}

std::string read(const fs::path &file) {
  std::ifstream in(file);
  return {std::istreambuf_iterator<char>(in), {}};
}
}  // namespace

namespace pl::modmenu {
bool registerModule(const ModuleInfo &info) {
  module = info;
  return true;
}
void unregisterModule(std::string_view id) {
  assert(module.moduleId == id);
  module = {};
}
bool setConfigSchemaJson(std::string_view id, std::string_view json) {
  assert(module.moduleId == id);
  std::lock_guard lock(bridge);
  schema = json;
  updated.notify_one();
  return !reject;
}
}  // namespace pl::modmenu

int main() {
  const fs::path root = "scripts/.build/menu-test";
  const auto data = root / "data";
  const auto config = root / "config/config.json";
  const auto downloads = root / "Download";
  fs::remove_all(root);
  fs::create_directories(downloads);
  logInit(data / "wyvern.log");
  status::reset();
  metrics::reset(true);
  Menu menu(downloads);
  status::setMode(RendererMode::Vulkan);
  std::string warning;
  Config startup = loadSettings(config, data, warning);
  assert(warning.empty() && startup.renderer == RendererMode::Vulkan);
  logConfig(startup);
  std::ofstream(config) << R"({"renderer":"gl"})";
  startup = loadSettings(config, data, warning);
  assert(warning.empty() && startup.renderer == RendererMode::Vulkan);
  logConfig(startup);
  logFlush();
  const auto startupLog = read(data / "wyvern.log");
  const auto first = startupLog.find("config: renderer=vulkan ");
  assert(first != std::string::npos && startupLog.find("config: renderer=vulkan ", first + 1) != std::string::npos);
  startup.readFrameItemCount = true;
  reject = true;
  assert(!menu.start("Wyvern", startup, config, data));
  assert(module.moduleId.empty());
  reject = false;
  assert(menu.start("Wyvern", startup, config, data));
  assert(module.modId == "Wyvern" && module.displayName == "Wyvern");
  std::ofstream(root / "initial.json") << waitFor("Active renderer: Vulkan");
  auto callback = module.onConfigChanged;
  auto change = [&](auto key, auto value) { callback(module.moduleId, key, value); };
  change("renderer", "gl-turbo");
  change("turboCap", "display");
  for (auto key : {"turboHeat","turboUpscale","turboInvalidate","turboFoveation"}) change(key, "true");
  change("measure", "true");
  change("uncapFps", "true");
  change("vulkanStrict", "false");
  assert(!fps_overlay::isEnabled());
  change("showFps", "true");
  assert(fps_overlay::isEnabled());
  auto settings = loadConfigFile(config);
  assert(settings.renderer == RendererMode::Vulkan && settings.turboCap == "off");
  assert(settings.showFps && settings.measure && settings.uncapFps && !settings.vulkanStrict);
  assert(!settings.turboHeat && !settings.turboUpscale && !settings.turboInvalidate && !settings.turboFoveation);
  change("showFps", "false");
  assert(!fps_overlay::isEnabled());
  change("renderer", "vulkan-clear");
  change("boost", "false");
  change("renderScale", "55");
  change("sharpening", "40");
  change("vulkanMaxTier", "2");
  const auto saved = read(config);
  change("turboCap", "42");
  change("renderer", "bogus");
  change("renderScale", "99x");
  change("sharpening", "101");
  change("sharpening", "-1");
  change("boost", "yes");
  change("vulkanMaxTier", "4");
  assert(read(config) == saved);
  auto next = loadConfigFile(config);
  assert(next.renderer == RendererMode::Vulkan && !next.boostEnabled && next.renderScale == 55);
  assert(next.sharpening == 0 && boost::renderScaleTarget() == 55 && boost::renderScaleSharpening() == 0);
  assert(next.vulkanMaxTier == 2 && next.readFrameItemCount);
  assert(startup.renderer == RendererMode::Vulkan && status::snapshot().mode == RendererMode::Vulkan);
  std::ofstream(root / "pending.json") << waitFor("Active renderer: Vulkan");

  status::setMode(RendererMode::Vulkan, "Test GPU", "1.2.3", 2);
  logError("sample error");
  waitFor("active tier 2");
  status::frames.fetch_add(60);
  metrics::present(1);
  metrics::present(20000001);
  waitFor("current,");
  logInfo("last buffered line");
  change("saveLog", "true");
  const auto result = waitFor("Saved to Downloads: Wyvern-log-");
  const auto file = fs::directory_iterator(downloads)->path();
  assert(result.find(file.filename().string()) != std::string::npos);
  const auto text = read(file);
  for (auto expected : {"Mode: vulkan", "Test GPU", "1.2.3", "active tier 2", "Last error: sample error",
                        "current,", "avg,", "min,", "max", "last buffered line", "1% low 50.00", "insufficient samples"})
    assert(text.find(expected) != std::string::npos);
  assert(text.ends_with(read(data / "wyvern.log")));
  assert(read(config) == saved);
  menu.stop();
  callback("wyvern.main", "renderer", "gl");
  assert(read(config) == saved && module.moduleId.empty());

  FpsStats fps;
  fps.sample(60, 1);
  fps.sample(0, 10);
  fps.sample(80, 2);
  assert(fps.low == 40 && fps.high == 60 && fps.total == 140 && fps.seconds == 3);
  Device device{"Phone123", "15", "Test GPU", "1.2.3", 2};
  const auto fallback = saveLog(data, root / "missing", device, status::snapshot(), fps);
  assert(fallback.starts_with("Downloads unavailable. Saved in Wyvern data: Wyvern-log-"));
  const auto copy = read(data / fallback.substr(fallback.find("Wyvern-log-")));
  assert(copy.starts_with("Wyvern\nModel: Phone123\nAndroid: 15\n"));
  assert(copy.ends_with(read(data / "wyvern.log")));
  assert(saveLog(root / "missing", downloads, device, {}, fps).starts_with("Cannot read"));

  // Safe mode menu: banner, restore previous settings button, usable per-feature toggles, and runtime watchdog update.
  {
    const fs::path smRoot = root / "safemode";
    const fs::path smData = smRoot / "data";
    const fs::path smCfg = smRoot / "config/config.json";
    fs::remove_all(smRoot);
    fs::create_directories(smData);

    Config prev;
    prev.renderer = RendererMode::GlTurbo;
    prev.boostEnabled = true;
    prev.measure = true;
    prev.turboUpscale = true;
    prev.turboCap = "60";
    assert(saveConfig(smCfg, prev));
    assert(writeLaunchMarker(smData, prev, false));

    Config loaded = loadConfigFile(smCfg);
    const SafeModeState sm = safeModeOnLoad(loaded, smCfg, smData);
    assert(sm.active && sm.canRestore && !hasActiveFeatures(loaded));

    Menu smMenu(downloads);
    assert(smMenu.start("Wyvern", loaded, smCfg, smData, sm));
    const auto smSchema = waitFor("Safe mode: last launch failed, settings reset (");
    assert(smSchema.find("\"id\":\"safeModeBanner\"") != std::string::npos);
    assert(smSchema.find("\"id\":\"restorePrevious\"") != std::string::npos);
    assert(smSchema.find("Restore previous settings") != std::string::npos);

    // Per-feature toggle remains usable in safe mode.
    auto smCb = module.onConfigChanged;
    smCb(module.moduleId, "measure", "true");
    assert(loadConfigFile(smCfg).measure);
    assert(!readLaunchMarker(smData).has_value());

    // Restore previous settings button restores previous.json and updates menu schema.
    smCb(module.moduleId, "restorePrevious", "true");
    const auto restoredSchema = waitFor("Previous settings restored. Restart Minecraft to apply.");
    assert(restoredSchema.find("\"id\":\"restorePrevious\"") == std::string::npos);
    const Config restoredCfg = loadConfigFile(smCfg);
    assert(restoredCfg.renderer == RendererMode::Vulkan && restoredCfg.turboUpscale && restoredCfg.turboCap == "60");

    // Runtime watchdog notification updates schema with watchdog banner and reset toggles.
    Config wdReset = makeSafeConfig(restoredCfg);
    SafeModeState wdState;
    wdState.active = true;
    wdState.watchdogTriggered = true;
    wdState.canRestore = true;
    wdState.reason = "FPS 0 for 10s; active: gl-turbo";
    smMenu.notifySafeMode(wdState, wdReset);
    const auto wdSchema = waitFor("FPS 0 for 10s");
    assert(wdSchema.find("gl-turbo") == std::string::npos);
    assert(wdSchema.find("\"id\":\"restorePrevious\"") != std::string::npos);
    smMenu.stop();
  }

  logShutdown();
  std::cout << "[PASS] V2 callbacks, pending settings, live status, log export, fallback and safe mode\n";
}
#endif

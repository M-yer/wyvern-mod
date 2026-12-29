#include "boost/android_perf.hpp"
#include "boost/boost_config.hpp"
#include "boost/render_scale.hpp"
#include "boost/upscaler.hpp"
#include "boost/wyvern_boost.h"
#include "loader/config.hpp"
#include "loader/log.hpp"
#include "menu.hpp"

#include <pl/ModMenu.hpp>

#include <cassert>
#include <cmath>
#include <condition_variable>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

struct SpyState {
  std::vector<int> installScales;
  std::vector<int> setTargetScales;
  std::vector<int> setSharpenings;
  std::vector<wyvern::boost::BoostConfig> perfConfigs;
  int currentTarget = 100;
  int currentSharpening = 0;
  bool installed = false;

  void reset() {
    installScales.clear();
    setTargetScales.clear();
    setSharpenings.clear();
    perfConfigs.clear();
    currentTarget = 100;
    currentSharpening = 0;
    installed = false;
  }
};

SpyState gSpy;
wyvern::boost::BilinearUpscaler gSpyUpscaler;

pl::modmenu::ModuleInfo gModule;
std::mutex gMenuMutex;
std::condition_variable gMenuCv;
std::string gMenuSchema;

}  // namespace

// Spy implementations for render_scale and android_perf to intercept calls from
// the real boost_init.cpp and menu.cpp translation units.
namespace wyvern::boost {

bool renderScaleInstall(int initialScalePercent) {
  gSpy.installScales.push_back(initialScalePercent);
  gSpy.currentTarget = initialScalePercent == 0 ? 100 : initialScalePercent;
  gSpy.installed = (initialScalePercent != 0);
  return true;
}

void renderScaleShutdown() {
  gSpy.installed = false;
  gSpy.currentTarget = 100;
}

void renderScaleSetTarget(int scalePercent) {
  gSpy.setTargetScales.push_back(scalePercent);
  gSpy.currentTarget = scalePercent;
}

int renderScaleTarget() { return gSpy.currentTarget; }

void renderScaleSetSharpening(int sharpeningPercent) {
  gSpy.setSharpenings.push_back(sharpeningPercent);
  gSpy.currentSharpening = sharpeningPercent;
}

int renderScaleSharpening() { return gSpy.currentSharpening; }
int renderScaleActivePercent() { return gSpy.installed ? gSpy.currentTarget : 100; }
bool renderScaleEnabled() { return gSpy.installed; }
IUpscaler &renderScaleUpscaler() { return gSpyUpscaler; }

int turboScale() { return gSpy.currentTarget; }
int turboSharpening() { return gSpy.currentSharpening; }
void paceTurbo() {}

void androidPerfStart(const BoostConfig &cfg) {
  gSpy.perfConfigs.push_back(cfg);
}

void androidPerfShutdown() {}

}  // namespace wyvern::boost

namespace pl::modmenu {
bool registerModule(const ModuleInfo &info) {
  gModule = info;
  return true;
}
void unregisterModule(std::string_view id) {
  assert(gModule.moduleId == id);
  gModule = {};
}
bool setConfigSchemaJson(std::string_view id, std::string_view json) {
  assert(gModule.moduleId == id);
  std::lock_guard lock(gMenuMutex);
  gMenuSchema = std::string(json);
  gMenuCv.notify_one();
  return true;
}
}  // namespace pl::modmenu

int main() {
  using namespace wyvern;

  // 1. Config defaults: renderScale == 100, sharpening == 0, boost == true.
  {
    const Config def{};
    assert(def.renderScale == 100);
    assert(def.sharpening == 0);
    assert(def.boostEnabled);

    std::string warn;
    const Config empty = parseConfigJson("{}", &warn);
    assert(warn.empty());
    assert(empty.renderScale == 100);
    assert(empty.sharpening == 0);
    assert(empty.boostEnabled);

    const Config repoDefault = loadConfigFile("config/config.json", &warn);
    assert(warn.empty());
    assert(repoDefault.renderer == RendererMode::Vulkan && !repoDefault.strictVulkan);
    assert(repoDefault.renderScale == 100);
    assert(repoDefault.sharpening == 0);
    assert(repoDefault.boostEnabled);

    const boost::BoostConfig boostDef{};
    assert(boostDef.renderScale == 100);
  }

  // 2. Launch path NEVER calls renderScaleInstall or androidPerfStart with scale < 100,
  //    even when saved config has renderScale = 60, and Boost never enables adaptive resolution.
  {
    const fs::path root = "scripts/.build/live-scale-test";
    const fs::path data = root / "data";
    fs::remove_all(root);
    fs::create_directories(data);

    // 2a. Normal GL + Boost ON with saved renderScale=60 -> install gets 100, never < 100.
    gSpy.reset();
    Config cfg;
    cfg.renderer = RendererMode::Gl;
    cfg.boostEnabled = true;
    cfg.renderScale = 60;
    cfg.sharpening = 0;
    startPerformance(data.c_str(), cfg, nullptr);
    assert(gSpy.installScales.size() == 1);
    assert(gSpy.installScales[0] == 100);
    assert(gSpy.setTargetScales.empty());
    assert(gSpy.perfConfigs.size() == 1);
    assert(gSpy.perfConfigs[0].renderScale == 100);
    assert(!gSpy.perfConfigs[0].vulkan);
    assert(!gSpy.perfConfigs[0].adaptive);  // Boost must not change resolution by itself
    wyvern_boost_shutdown();

    // Vulkan uses the same game-level resize hook as Normal GL.
    gSpy.reset();
    cfg.renderer = RendererMode::Vulkan;
    startPerformance(data.c_str(), cfg, nullptr);
    assert(gSpy.perfConfigs.size() == 1 && gSpy.perfConfigs[0].vulkan);
    assert(gSpy.installScales.size() == 1 && gSpy.installScales[0] == 100);
    assert(gSpy.setTargetScales.empty());
    wyvern_boost_shutdown();

    // 2b. GL Turbo + turboUpscale ON with saved renderScale=65 -> launch scale is still 100.
    gSpy.reset();
    Config turboCfg;
    turboCfg.renderer = RendererMode::GlTurbo;
    turboCfg.turboUpscale = true;
    turboCfg.renderScale = 65;
    startPerformance(data.c_str(), turboCfg, nullptr);
    for (int s : gSpy.installScales) {
      assert(s == 0 || s == 100);
    }
    assert(gSpy.setTargetScales.empty());
    assert(gSpy.perfConfigs.size() == 1);
    assert(gSpy.perfConfigs[0].renderScale == 100);
    wyvern_boost_shutdown();

    // 2c. Legacy wyvern_boost_init(dir, 55) -> still installs 100, never 55.
    gSpy.reset();
    wyvern_boost_init(data.c_str(), 55);
    assert(gSpy.installScales.size() == 1 && gSpy.installScales[0] == 100);
    assert(gSpy.setTargetScales.empty());
    assert(gSpy.perfConfigs.size() == 1 && gSpy.perfConfigs[0].renderScale == 100);
    wyvern_boost_shutdown();

    // 3. Menu: saved renderScale is shown, NOT applied on start; moving the slider calls
    //    renderScaleSetTarget with the exact value, and hidden controls are ignored.
    gSpy.reset();
    const fs::path cfgPath = root / "config/config.json";
    logInit(data / "wyvern.log");
    Config startup;
    startup.renderScale = 75;  // saved from previous session
    startup.sharpening = 0;
    Menu menu(root / "Download");
    assert(menu.start("Wyvern", startup, cfgPath, data));
    assert(gSpy.setTargetScales.empty());  // saved value NOT applied on menu start

    {
      std::unique_lock lock(gMenuMutex);
      assert(gMenuCv.wait_for(lock, std::chrono::seconds(5),
                              [] { return gMenuSchema.find("\"id\":\"renderScale\"") != std::string::npos; }));
      assert(gMenuSchema.find("Restart Minecraft to apply renderer choice") == std::string::npos);
    }

    auto cb = gModule.onConfigChanged;
    cb(gModule.moduleId, "renderScale", "65");
    assert(gSpy.setTargetScales.size() == 1 && gSpy.setTargetScales[0] == 65);

    cb(gModule.moduleId, "renderScale", "100");
    assert(gSpy.setTargetScales.size() == 2 && gSpy.setTargetScales[1] == 100);

    // Out-of-range / invalid values do NOT call renderScaleSetTarget.
    cb(gModule.moduleId, "renderScale", "49");
    cb(gModule.moduleId, "renderScale", "101");
    cb(gModule.moduleId, "renderScale", "bad");
    assert(gSpy.setTargetScales.size() == 2);

    cb(gModule.moduleId, "sharpening", "50");
    assert(gSpy.setSharpenings.empty());

    menu.stop();
    logShutdown();
    fs::remove_all(root);
  }

  // 4. Sharpening 0 adds no extra pass/cost.
  {
    assert(!boost::sharpeningRequiresPass(0));
    assert(boost::sharpeningRequiresPass(1));
    assert(boost::sharpeningRequiresPass(100));
    assert(std::fabs(boost::sharpeningToStrength(0) - 0.0f) < 1e-6f);
    assert(std::fabs(boost::sharpeningToEdgeSharpness(0) - 1.0f) < 1e-6f);
    boost::UpscaleFrameDesc desc{};
    assert(desc.sharpness == 0.0f);
    assert(!gSpyUpscaler.requiresOffscreenTarget());
  }

  std::cout << "[PASS] live-scale: default=100, launch never <100, slider live target, sharpening 0 no pass\n";
  return 0;
}

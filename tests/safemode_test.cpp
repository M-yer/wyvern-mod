#include "safemode.hpp"
#include "adapter/gl_recovery.hpp"
#include "loader/log.hpp"

#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>

namespace fs = std::filesystem;
using namespace wyvern;

namespace {

Config makeTurboConfig() {
  Config c;
  c.renderer = RendererMode::GlTurbo;
  c.boostEnabled = true;
  c.measure = true;
  c.uncapFps = true;
  c.customShaders = true;
  c.turboCap = "60";
  c.turboHeat = true;
  c.turboUpscale = true;
  c.turboFoveation = true;
  c.turboInvalidate = true;
  c.renderScale = 65;
  c.vulkanMaxTier = 2;
  return c;
}

void testPureConfigHelpers() {
  const Config turbo = makeTurboConfig();
  assert(hasActiveFeatures(turbo));
  const std::string desc = describeActiveFeatures(turbo);
  for (auto expected : {"gl-turbo", "boost", "measure", "uncapFps", "customShaders", "turboCap=60",
                        "turboHeat", "turboUpscale", "turboFoveation", "turboInvalidate"}) {
    assert(desc.find(expected) != std::string::npos);
  }

  const Config safe = makeSafeConfig(turbo);
  assert(!hasActiveFeatures(safe));
  assert(safe.renderer == RendererMode::Vulkan && !safe.strictVulkan);
  assert(!safe.boostEnabled);
  assert(!safe.measure && !safe.uncapFps && !safe.customShaders);
  assert(safe.turboCap == "off");
  assert(!safe.turboHeat && !safe.turboUpscale && !safe.turboFoveation && !safe.turboInvalidate);
  assert(safe.renderScale == 65 && safe.vulkanMaxTier == 2);
  assert(describeActiveFeatures(safe) == "none");

  // Every single non-default feature individually marks hasActiveFeatures true.
  {
    Config c = safe; c.renderer = RendererMode::Gl; assert(hasActiveFeatures(c));
  }
  {
    Config c = safe; c.renderer = RendererMode::Proxy; assert(hasActiveFeatures(c));
  }
  {
    Config c = safe; c.boostEnabled = true; assert(hasActiveFeatures(c));
  }
  {
    Config c = safe; c.showFps = true; assert(hasActiveFeatures(c));
  }
  {
    Config c = safe; c.measure = true; assert(hasActiveFeatures(c));
  }
  {
    Config c = safe; c.uncapFps = true; assert(hasActiveFeatures(c));
  }
  {
    Config c = safe; c.customShaders = true; assert(hasActiveFeatures(c));
  }
  {
    Config c = safe; c.turboCap = "display"; assert(hasActiveFeatures(c));
  }
  {
    Config c = safe; c.turboHeat = true; assert(hasActiveFeatures(c));
  }
  {
    Config c = safe; c.turboUpscale = true; assert(hasActiveFeatures(c));
  }
  {
    Config c = safe; c.turboFoveation = true; assert(hasActiveFeatures(c));
  }
  {
    Config c = safe; c.turboInvalidate = true; assert(hasActiveFeatures(c));
  }
  {
    Config c = safe; c.optTerrainMasks = true; assert(hasActiveFeatures(c));
  }
  {
    Config c = safe; c.optMaterialCache = true; assert(hasActiveFeatures(c));
  }
  {
    Config c = safe; c.optChunkSort = true; assert(hasActiveFeatures(c));
  }
  {
    Config c = safe; c.optHideParticles = true; assert(hasActiveFeatures(c));
  }
  {
    Config c = safe; c.optEntityCullDist = 48; assert(hasActiveFeatures(c));
  }
}

void testMarkerFormatAndBanner() {
  LaunchMarker orig;
  orig.timestamp = "2026-12-15T19:30:00Z";
  orig.epochMs = 1797363000123LL;
  orig.features = "gl-turbo, boost, turboUpscale";
  orig.safeMode = false;

  const std::string encoded = formatLaunchMarker(orig);
  const LaunchMarker parsed = parseLaunchMarker(encoded);
  assert(parsed.timestamp == orig.timestamp);
  assert(parsed.epochMs == orig.epochMs);
  assert(parsed.features == orig.features);
  assert(!parsed.safeMode);

  const std::string reason = formatSafeModeReason(parsed);
  assert(reason.find("gl-turbo, boost, turboUpscale") != std::string::npos);

  SafeModeState startup;
  startup.active = true;
  startup.reason = reason;
  assert(formatSafeModeBanner(startup) ==
         "Safe mode: last launch failed, settings reset (previous launch did not start cleanly)");

  const LaunchMarker corrupt = parseLaunchMarker("garbage without equals\n");
  assert(corrupt.features.empty() && corrupt.epochMs == 0);
  assert(formatSafeModeReason(corrupt) == "previous launch did not start cleanly");

  SafeModeState wd;
  wd.active = true;
  wd.watchdogTriggered = true;
  wd.reason = "FPS 0 for 10s; active: gl-turbo";
  assert(formatSafeModeBanner(wd) == "Safe mode: watchdog disabled active features, settings reset (FPS 0 for 10s)");

  SafeModeState restored;
  restored.active = true;
  restored.restored = true;
  assert(formatSafeModeBanner(restored).find("Previous settings restored") != std::string::npos);
}

void testMarkerAndSafeModeLifecycle() {
  const fs::path root = "scripts/.build/safemode-test";
  const fs::path dataDir = root / "data";
  const fs::path configPath = root / "config/config.json";
  fs::remove_all(root);
  fs::create_directories(dataDir);

  // 1. Clean launch writes launch.marker and does not activate safe mode.
  Config cfg = makeTurboConfig();
  assert(saveConfig(configPath, cfg));
  SafeModeState s1 = safeModeOnLoad(cfg, configPath, dataDir);
  assert(!s1.active);
  assert(cfg.renderer == RendererMode::GlTurbo && cfg.turboUpscale);
  const auto m1 = readLaunchMarker(dataDir);
  assert(m1.has_value());
  assert(!m1->timestamp.empty() && m1->epochMs > 0);
  assert(m1->features.find("gl-turbo") != std::string::npos);
  assert(!m1->safeMode);

  // 2. Healthy launch clears marker; next launch starts normally.
  assert(clearLaunchMarker(dataDir));
  assert(!readLaunchMarker(dataDir).has_value());
  SafeModeState s2 = safeModeOnLoad(cfg, configPath, dataDir);
  assert(!s2.active);
  assert(readLaunchMarker(dataDir).has_value());

  // 3. Simulated crash/hang: marker remains on disk -> next load enters SAFE MODE.
  Config loaded = loadConfigFile(configPath);
  SafeModeState s3 = safeModeOnLoad(loaded, configPath, dataDir);
  assert(s3.active && s3.canRestore && !s3.watchdogTriggered);
  assert(s3.reason.find("gl-turbo") != std::string::npos);
  assert(!hasActiveFeatures(loaded));
  assert(loaded.renderer == RendererMode::Vulkan && !loaded.strictVulkan && !loaded.boostEnabled && !loaded.measure);

  // config.json is now reset to safe settings; previous.json has the turbo config.
  const Config diskCfg = loadConfigFile(configPath);
  assert(!hasActiveFeatures(diskCfg));
  const Config prevCfg = loadConfigFile(previousConfigPath(configPath));
  assert(prevCfg.renderer == RendererMode::Vulkan && prevCfg.turboUpscale && prevCfg.turboCap == "60");
  assert(prevCfg.renderScale == 65 && prevCfg.vulkanMaxTier == 2);

  // 4. Repeated failure before clearing marker does NOT overwrite previous.json with safe config.
  Config loadedAgain = loadConfigFile(configPath);
  SafeModeState s4 = safeModeOnLoad(loadedAgain, configPath, dataDir);
  assert(s4.active && s4.canRestore);
  const Config stillPrev = loadConfigFile(previousConfigPath(configPath));
  assert(stillPrev.renderer == RendererMode::Vulkan && stillPrev.turboUpscale);

  // 5. Restore previous settings puts config back, removes previous.json, clears marker.
  Config restored;
  assert(restorePreviousSettings(configPath, dataDir, restored));
  assert(restored.renderer == RendererMode::Vulkan && restored.turboUpscale && restored.turboCap == "60");
  assert(!fs::exists(previousConfigPath(configPath)));
  assert(!readLaunchMarker(dataDir).has_value());
  const Config restoredOnDisk = loadConfigFile(configPath);
  assert(restoredOnDisk.renderer == RendererMode::Vulkan && restoredOnDisk.turboUpscale);

  // Next launch after restore does NOT trip safe mode immediately.
  Config nextLoad = loadConfigFile(configPath);
  SafeModeState s5 = safeModeOnLoad(nextLoad, configPath, dataDir);
  assert(!s5.active);
  assert(nextLoad.renderer == RendererMode::Vulkan);

  // 6. Corrupt previous.json fails restore cleanly without modifying config.json.
  {
    std::ofstream bad(previousConfigPath(configPath));
    bad << "{not valid json";
  }
  Config dummy;
  assert(!restorePreviousSettings(configPath, dataDir, dummy));
  assert(loadConfigFile(configPath).renderer == RendererMode::Vulkan);

  // 7. safeModeOnWatchdog saves previous.json and resets config.json.
  fs::remove(previousConfigPath(configPath));
  Config active = makeTurboConfig();
  assert(saveConfig(configPath, active));
  SafeModeState wd = safeModeOnWatchdog(active, configPath, dataDir, "FPS 0 for 10s; active: gl-turbo");
  assert(wd.active && wd.watchdogTriggered && wd.canRestore);
  assert(!hasActiveFeatures(active));
  assert(!hasActiveFeatures(loadConfigFile(configPath)));
  assert(loadConfigFile(previousConfigPath(configPath)).renderer == RendererMode::Vulkan);
}

void testWatchdogTracker() {
  // 1. Clears marker after 120 presented frames with FPS > 0.
  {
    WatchdogTracker wd;
    wd.reset(1000, 0, true, "gl-turbo");
    // Same-timestamp tick does not credit frames (elapsedMs == 0).
    auto a0 = wd.tick(1000, 120);
    assert(!a0.clearMarker && !a0.tripWatchdog && wd.healthyFrames() == 0);

    wd.reset(1000, 0, true, "gl-turbo");
    auto a1 = wd.tick(2000, 60);
    assert(!a1.clearMarker && !a1.tripWatchdog && wd.healthyFrames() == 60);
    auto a2 = wd.tick(3000, 119);
    assert(!a2.clearMarker && !a2.tripWatchdog && wd.healthyFrames() == 119);
    auto a3 = wd.tick(3500, 120);
    assert(a3.clearMarker && !a3.tripWatchdog && wd.markerCleared());
    // Does not clear a second time.
    auto a4 = wd.tick(4000, 180);
    assert(!a4.clearMarker && !a4.tripWatchdog);
  }

  // 2. Frame source hooked but nothing counted yet (menu/launcher open before the game
  //    renders): the stall detector is not armed, so it never trips.
  {
    WatchdogTracker wd;
    wd.reset(0, 0, true, "boost, measure");
    assert(!wd.tick(5000, 0).tripWatchdog);
    assert(!wd.tick(10000, 0).tripWatchdog);
    assert(!wd.tick(120000, 0).tripWatchdog);
    assert(!wd.markerCleared());  // a frame source exists: only 120 frames clear the marker
    // Once the first frame is counted, a 10 s stall trips exactly once.
    assert(!wd.tick(121000, 5).tripWatchdog);
    assert(!wd.tick(130999, 5).tripWatchdog);
    auto tripped = wd.tick(131000, 5);
    assert(tripped.tripWatchdog && !tripped.clearMarker);
    assert(tripped.reason.find("FPS 0 for 10s") != std::string::npos);
    assert(tripped.reason.find("boost, measure") != std::string::npos);
    assert(!wd.tick(150000, 5).tripWatchdog);
  }

  // 2b. No frame source (gl + Boost off + Measure off, i.e. safe mode itself): frames stay 0,
  //     marker clears after 30 s alive, watchdog never trips.
  {
    WatchdogTracker wd;
    wd.reset(0, 0, false, "none");
    assert(!wd.tick(10000, 0, false).clearMarker);
    assert(!wd.tick(29999, 0, false).clearMarker);
    auto cleared = wd.tick(30000, 0, false);
    assert(cleared.clearMarker && !cleared.tripWatchdog && wd.markerCleared());
    assert(!wd.tick(60000, 0, false).clearMarker);  // only once
    assert(!wd.tick(600000, 0, false).tripWatchdog);
  }

  // 2c. No frame source but features active (e.g. Boost's eglSwap hook failed): still
  //     clears at 30 s and never trips, since there is nothing to measure a stall with.
  {
    WatchdogTracker wd;
    wd.reset(0, 0, true, "boost");
    assert(!wd.tick(20000, 0, false).tripWatchdog);
    auto cleared = wd.tick(31000, 0, false);
    assert(cleared.clearMarker && !cleared.tripWatchdog);
    assert(!wd.tick(90000, 0, false).tripWatchdog);
  }

  // 2d. Frame source appears late (Boost thread hooks eglSwap after a few seconds):
  //     the 120-frame rule applies, the 30 s fallback does not.
  {
    WatchdogTracker wd;
    wd.reset(0, 0, true, "boost");
    assert(!wd.tick(2000, 0, false).clearMarker);
    assert(!wd.tick(40000, 0, true).clearMarker);
    assert(!wd.tick(41000, 60, true).clearMarker);
    assert(wd.tick(42000, 120, true).clearMarker);
  }

  // 3. Zoomed loading screen: 3 frames rendered, then FPS == 0 for 10 s -> trips watchdog.
  {
    WatchdogTracker wd;
    wd.reset(0, 0, true, "gl-turbo, turboUpscale");
    auto a1 = wd.tick(1000, 3);
    assert(!a1.clearMarker && !a1.tripWatchdog && wd.healthyFrames() == 3);
    assert(!wd.tick(10999, 3).tripWatchdog);
    auto tripped = wd.tick(11000, 3);
    assert(tripped.tripWatchdog && !wd.markerCleared());
    assert(tripped.reason.find("FPS 0 for 10s") != std::string::npos);
    assert(tripped.reason.find("gl-turbo, turboUpscale") != std::string::npos);
  }

  // 4. Slow startup (9.5 s before first frame) recovers cleanly without tripping.
  {
    WatchdogTracker wd;
    wd.reset(0, 0, true, "vulkan");
    assert(!wd.tick(9500, 0).tripWatchdog);
    assert(!wd.tick(9600, 1).tripWatchdog);
    assert(!wd.tick(11000, 60).tripWatchdog);
    auto cleared = wd.tick(12000, 120);
    assert(cleared.clearMarker && !cleared.tripWatchdog);
  }

  // 5. Post-healthy stall: clears marker at 120 frames, a later stall never trips.
  {
    WatchdogTracker wd;
    wd.reset(0, 0, true, "vulkan");
    assert(wd.tick(2000, 120).clearMarker);
    assert(!wd.tick(5000, 300).tripWatchdog);
    assert(!wd.tick(14999, 300).tripWatchdog);
    // Healthy launch proven: a later stall (app in background) must not trip.
    assert(!wd.tick(15000, 300).tripWatchdog);
    assert(!wd.tick(600000, 300).tripWatchdog);
  }

  // 6. No active features (safe mode): 0 FPS for 30 s never trips watchdog, 120 frames still clears marker.
  {
    WatchdogTracker wd;
    wd.reset(0, 0, false, "none");
    assert(!wd.tick(15000, 0).tripWatchdog);
    assert(!wd.tick(30000, 0).tripWatchdog);
    auto cleared = wd.tick(32000, 120);
    assert(cleared.clearMarker && !cleared.tripWatchdog);
  }

  // 7. Frame counter reset / backward clock do not underflow or falsely trigger.
  {
    WatchdogTracker wd;
    wd.reset(1000, 50, true, "boost");
    auto r1 = wd.tick(2000, 10);  // counter reset
    assert(!r1.clearMarker && !r1.tripWatchdog && wd.healthyFrames() == 0);
    auto r2 = wd.tick(1500, 20);  // backward clock
    assert(!r2.clearMarker && !r2.tripWatchdog);
  }
}

void testWatchdogRunner() {
  // Runner clears marker once frames hit threshold.
  {
    std::atomic<uint64_t> frames{0};
    std::mutex m;
    std::condition_variable cv;
    bool cleared = false;
    bool tripped = false;

    SafeModeWatchdog wd;
    Config safe = makeSafeConfig({});
    wd.start(
        safe,
        [&] { return frames.load(); },
        [&] {
          std::lock_guard lock(m);
          cleared = true;
          cv.notify_all();
        },
        [&](const std::string &) {
          std::lock_guard lock(m);
          tripped = true;
          cv.notify_all();
        },
        std::chrono::milliseconds(10),
        /*clearFrames=*/10,
        /*timeoutMs=*/500);

    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    frames.store(10);

    std::unique_lock lock(m);
    assert(cv.wait_for(lock, std::chrono::seconds(2), [&] { return cleared; }));
    assert(!tripped);
    lock.unlock();
    wd.stop();
  }

  // Runner trips when frames stall with active features (armed after the first frame).
  {
    std::atomic<uint64_t> frames{0};
    std::mutex m;
    std::condition_variable cv;
    bool tripped = false;
    std::string reason;

    SafeModeWatchdog wd;
    Config active = makeTurboConfig();
    wd.start(
        active,
        [&] { return frames.load(); },
        [] {},
        [&](const std::string &why) {
          std::lock_guard lock(m);
          tripped = true;
          reason = why;
          cv.notify_all();
        },
        std::chrono::milliseconds(10),
        /*clearFrames=*/120,
        /*timeoutMs=*/40);

    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    {
      std::lock_guard lock(m);
      assert(!tripped);  // no frame counted yet: not armed
    }
    frames.store(1);

    std::unique_lock lock(m);
    assert(cv.wait_for(lock, std::chrono::seconds(2), [&] { return tripped; }));
    assert(reason.find("gl-turbo") != std::string::npos);
    lock.unlock();
    wd.stop();
  }

  // Runner without a frame source clears the marker after the uptime threshold.
  {
    std::mutex m;
    std::condition_variable cv;
    bool cleared = false;
    bool tripped = false;

    SafeModeWatchdog wd;
    wd.start(
        makeSafeConfig({}),
        [] { return uint64_t{0}; },
        [&] {
          std::lock_guard lock(m);
          cleared = true;
          cv.notify_all();
        },
        [&](const std::string &) { tripped = true; },
        std::chrono::milliseconds(10),
        /*clearFrames=*/120,
        /*timeoutMs=*/40,
        [] { return false; },
        /*noSourceClearMs=*/50);

    std::unique_lock lock(m);
    assert(cv.wait_for(lock, std::chrono::seconds(2), [&] { return cleared; }));
    assert(!tripped);
    lock.unlock();
    wd.stop();
  }
}

}  // namespace

void testCrashLoopEndsOnGl() {
  using adapter::VulkanGuard;
  const fs::path root = "scripts/.build/safemode-loop";
  fs::remove_all(root);
  VulkanGuard::build = "test";
  const fs::path data = root / "data", config = root / "config" / "config.json";
  const VulkanGuard guard(data);
  Config cfg;
  safeModeOnLoad(cfg, config, data);  // launch 1 dies: its marker stays
  assert(!guard.blocked());
  safeModeOnLoad(cfg, config, data);  // launch 2 is the one retry, and dies too
  assert(!guard.blocked());
  safeModeOnLoad(cfg, config, data);  // launch 3
  assert(guard.blocked());
  clearLaunchMarker(data);
  safeModeOnLoad(cfg, config, data);  // healthy GL launch keeps OpenGL
  assert(guard.blocked());

  guard.reset();
  Config gl;
  gl.renderer = RendererMode::Gl;
  writeLaunchMarker(data, gl, false);  // a crash on GL says nothing about Vulkan
  safeModeOnLoad(cfg, config, data);
  assert(guard.failures() == 0);
  std::cout << "[PASS] crash loop falls back to OpenGL after one retry\n";
}

int main() {
  testPureConfigHelpers();
  testMarkerFormatAndBanner();
  testMarkerAndSafeModeLifecycle();
  testCrashLoopEndsOnGl();
  testWatchdogTracker();
  testWatchdogRunner();
  std::cout << "[PASS] Safe mode marker, config reset/restore, watchdog tracker and runner\n";
  return 0;
}

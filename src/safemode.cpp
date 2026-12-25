#include "safemode.hpp"

#include "loader/log.hpp"

#include <charconv>
#include <ctime>
#include <fstream>
#include <sstream>
#include <system_error>
#include <vector>

namespace wyvern {
namespace {

int64_t steadyNowMs() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

int64_t systemNowMs() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

std::string formatUtcTimestamp(int64_t epochMs) {
  std::time_t secs = static_cast<std::time_t>(epochMs / 1000);
  std::tm utc{};
  gmtime_r(&secs, &utc);
  char buf[32]{};
  std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &utc);
  return buf;
}

std::string_view trimView(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) {
    s.remove_prefix(1);
  }
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
    s.remove_suffix(1);
  }
  return s;
}

bool fileExists(const std::filesystem::path &path) {
  if (path.empty()) return false;
  std::error_code ec;
  return std::filesystem::exists(path, ec) && !ec;
}

bool savePreviousSnapshot(const std::filesystem::path &configPath, const Config &previous) {
  const auto prevPath = previousConfigPath(configPath);
  if (prevPath.empty()) return false;
  // Never clobber an existing previous.json with an already-safe config from a repeated failure.
  if (hasActiveFeatures(previous) || !fileExists(prevPath)) {
    saveConfig(prevPath, previous);
  }
  return fileExists(prevPath);
}

}  // namespace

bool hasActiveFeatures(const Config &cfg) {
  return cfg.renderer != RendererMode::Vulkan ||
         cfg.boostEnabled ||
         cfg.showFps ||
         cfg.measure ||
         cfg.uncapFps ||
         cfg.optTerrainMasks ||
         cfg.optMaterialCache ||
         cfg.optChunkSort ||
         cfg.optHideParticles ||
         cfg.optHideClouds ||
         cfg.optHideWeather ||
         cfg.optHideShadows ||
         cfg.optPauseTexAnim ||
         cfg.optEntityCullDist > 0 ||
         cfg.turboCap != "off" ||
         cfg.turboHeat ||
         cfg.turboUpscale ||
         cfg.turboFoveation ||
         cfg.turboInvalidate;
}

Config makeSafeConfig(const Config &cfg) {
  Config safe = cfg;
  safe.renderer = RendererMode::Vulkan;
  safe.boostEnabled = false;
  safe.showFps = false;
  safe.vulkanStrict = true;
  safe.measure = false;
  safe.uncapFps = false;
  safe.optTerrainMasks = false;
  safe.optMaterialCache = false;
  safe.optChunkSort = false;
  safe.optHideParticles = false;
  safe.optHideClouds = false;
  safe.optHideWeather = false;
  safe.optHideShadows = false;
  safe.optPauseTexAnim = false;
  safe.optEntityCullDist = 0;
  safe.turboCap = "off";
  safe.turboHeat = false;
  safe.turboUpscale = false;
  safe.turboFoveation = false;
  safe.turboInvalidate = false;
  return safe;
}

std::string describeActiveFeatures(const Config &cfg) {
  std::vector<std::string> items;
  if (cfg.renderer != RendererMode::Vulkan) items.emplace_back(rendererModeName(cfg.renderer));
  if (cfg.boostEnabled) items.emplace_back("boost");
  if (cfg.showFps) items.emplace_back("showFps");
  if (cfg.measure) items.emplace_back("measure");
  if (cfg.uncapFps) items.emplace_back("uncapFps");
  if (cfg.optTerrainMasks) items.emplace_back("optTerrainMasks");
  if (cfg.optMaterialCache) items.emplace_back("optMaterialCache");
  if (cfg.optChunkSort) items.emplace_back("optChunkSort");
  if (cfg.optHideParticles) items.emplace_back("optHideParticles");
  if (cfg.optHideClouds) items.emplace_back("optHideClouds");
  if (cfg.optHideWeather) items.emplace_back("optHideWeather");
  if (cfg.optHideShadows) items.emplace_back("optHideShadows");
  if (cfg.optPauseTexAnim) items.emplace_back("optPauseTexAnim");
  if (cfg.optEntityCullDist > 0) items.emplace_back("optEntityCullDist=" + std::to_string(cfg.optEntityCullDist));
  if (cfg.turboCap != "off") items.emplace_back("turboCap=" + cfg.turboCap);
  if (cfg.turboHeat) items.emplace_back("turboHeat");
  if (cfg.turboUpscale) items.emplace_back("turboUpscale");
  if (cfg.turboFoveation) items.emplace_back("turboFoveation");
  if (cfg.turboInvalidate) items.emplace_back("turboInvalidate");
  if (items.empty()) return "none";

  std::string out;
  for (size_t i = 0; i < items.size(); ++i) {
    if (i) out += ", ";
    out += items[i];
  }
  return out;
}

std::string formatLaunchMarker(const LaunchMarker &marker) {
  std::ostringstream out;
  out << "timestamp=" << marker.timestamp << '\n'
      << "epoch_ms=" << marker.epochMs << '\n'
      << "features=" << (marker.features.empty() ? "none" : marker.features) << '\n'
      << "safe_mode=" << (marker.safeMode ? "1" : "0") << '\n';
  return out.str();
}

LaunchMarker parseLaunchMarker(std::string_view text) {
  LaunchMarker marker;
  size_t start = 0;
  while (start < text.size()) {
    const size_t end = text.find('\n', start);
    const std::string_view line = trimView(
        end == std::string_view::npos ? text.substr(start) : text.substr(start, end - start));
    start = (end == std::string_view::npos) ? text.size() : end + 1;
    const size_t eq = line.find('=');
    if (eq == std::string_view::npos) continue;
    const std::string_view key = trimView(line.substr(0, eq));
    const std::string_view value = trimView(line.substr(eq + 1));
    if (key == "timestamp") {
      marker.timestamp = std::string(value);
    } else if (key == "epoch_ms") {
      int64_t parsed = 0;
      const auto res = std::from_chars(value.data(), value.data() + value.size(), parsed);
      if (res.ec == std::errc{} && res.ptr == value.data() + value.size()) {
        marker.epochMs = parsed;
      }
    } else if (key == "features") {
      marker.features = std::string(value);
    } else if (key == "safe_mode") {
      marker.safeMode = (value == "1" || value == "true");
    }
  }
  return marker;
}

std::string formatSafeModeReason(const LaunchMarker &previous) {
  if (!previous.features.empty() && previous.features != "none") {
    return "previous launch did not start cleanly; active: " + previous.features;
  }
  return "previous launch did not start cleanly";
}

std::string formatSafeModeBanner(const SafeModeState &state, bool chinese) {
  if (state.restored) {
    return chinese ? "已恢复上一次的设置。重启 Minecraft 后生效。"
                   : "Previous settings restored. Restart Minecraft to apply.";
  }
  const std::string reason = state.reason.empty() ? "unknown reason" : state.reason;
  // Older launch markers may name renderers that are no longer selectable.
  const auto summary = reason.substr(0, reason.find("; active:"));
  if (chinese) {
    std::string reasonText;
    if (summary.empty() || summary == "unknown reason") {
      reasonText = "未知原因";
    } else if (summary.starts_with("previous launch did not start cleanly")) {
      reasonText = "上次启动未正常完成";
    } else if (summary.starts_with("FPS 0 for ")) {
      const auto count = summary.substr(10);
      const auto end = count.find('s');
      reasonText = "FPS 持续为 0 达 " + (end == std::string::npos ? count : count.substr(0, end)) + " 秒";
    } else {
      reasonText = summary;
    }
    return std::string(state.watchdogTriggered
                           ? "安全模式：看门狗已停用启用中的功能，设置已重置（"
                           : "安全模式：上次启动失败，设置已重置（") +
           reasonText + "）";
  }
  if (state.watchdogTriggered) {
    return "Safe mode: watchdog disabled active features, settings reset (" + summary + ")";
  }
  return "Safe mode: last launch failed, settings reset (" + summary + ")";
}

std::filesystem::path launchMarkerPath(const std::filesystem::path &dataDir) {
  if (dataDir.empty()) return {};
  return dataDir / "launch.marker";
}

std::filesystem::path previousConfigPath(const std::filesystem::path &configPath) {
  if (configPath.empty()) return {};
  return configPath.parent_path() / "previous.json";
}

void WatchdogTracker::reset(int64_t startMs, uint64_t initialFrames, bool activeFeatures,
                            std::string activeSummary, uint64_t clearFrames, int64_t timeoutMs,
                            int64_t noSourceClearMs) {
  mStartMs = startMs;
  mNoSourceClearMs = noSourceClearMs;
  mLastTickMs = startMs;
  mLastProgressMs = startMs;
  mLastFrames = initialFrames;
  mHealthyFrames = 0;
  mClearFrames = clearFrames;
  mTimeoutMs = timeoutMs;
  mActiveFeatures = activeFeatures;
  mMarkerCleared = false;
  mTripped = false;
  mActiveSummary = std::move(activeSummary);
}

WatchdogAction WatchdogTracker::tick(int64_t nowMs, uint64_t totalFrames, bool frameSource) {
  WatchdogAction out;
  if (nowMs < mLastTickMs) {
    mLastTickMs = nowMs;
    mLastProgressMs = nowMs;
    mLastFrames = totalFrames;
    return out;
  }

  const int64_t elapsedMs = nowMs - mLastTickMs;
  mLastTickMs = nowMs;

  if (totalFrames < mLastFrames) {
    mLastFrames = totalFrames;
    return out;
  }

  const uint64_t deltaFrames = totalFrames - mLastFrames;
  if (deltaFrames > 0) {
    mLastFrames = totalFrames;
    mLastProgressMs = nowMs;
    // Only credit frames when elapsed time is positive so instantaneous FPS > 0.
    if (elapsedMs > 0) {
      mHealthyFrames += deltaFrames;
      if (!mMarkerCleared && mHealthyFrames >= mClearFrames) {
        mMarkerCleared = true;
        out.clearMarker = true;
      }
    }
    return out;
  }

  if (!frameSource) {
    if (!mMarkerCleared && nowMs - mStartMs >= mNoSourceClearMs) {
      mMarkerCleared = true;
      out.clearMarker = true;
    }
    return out;
  }

  const int64_t stallMs = nowMs - mLastProgressMs;
  // After a healthy launch, FPS 0 means paused/backgrounded/loading (tester log 12-15: false trip
  // while the app was in the background), and Vulkan failures already fall back via recover().
  if (!mTripped && !mMarkerCleared && mActiveFeatures && mHealthyFrames > 0 && stallMs >= mTimeoutMs) {
    mTripped = true;
    out.tripWatchdog = true;
    out.reason = "FPS 0 for " + std::to_string(mTimeoutMs / 1000) + "s";
    if (!mActiveSummary.empty() && mActiveSummary != "none") {
      out.reason += "; active: " + mActiveSummary;
    }
  }
  return out;
}

bool writeLaunchMarker(const std::filesystem::path &dataDir, const Config &effective,
                       bool safeMode, int64_t epochMs, std::string timestamp) {
  const auto path = launchMarkerPath(dataDir);
  if (path.empty()) return false;
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  if (ec) return false;

  if (epochMs == 0) epochMs = systemNowMs();
  if (timestamp.empty()) timestamp = formatUtcTimestamp(epochMs);

  LaunchMarker marker;
  marker.timestamp = std::move(timestamp);
  marker.epochMs = epochMs;
  marker.features = describeActiveFeatures(effective);
  marker.safeMode = safeMode;

  auto tmp = path;
  tmp += ".tmp";
  std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
  out << formatLaunchMarker(marker);
  out.close();
  if (!out) return false;
  std::filesystem::rename(tmp, path, ec);
  return !ec;
}

std::optional<LaunchMarker> readLaunchMarker(const std::filesystem::path &dataDir) {
  const auto path = launchMarkerPath(dataDir);
  if (!fileExists(path)) return std::nullopt;
  std::ifstream in(path, std::ios::binary);
  if (!in.is_open()) return LaunchMarker{};
  std::ostringstream ss;
  ss << in.rdbuf();
  return parseLaunchMarker(ss.str());
}

bool clearLaunchMarker(const std::filesystem::path &dataDir) {
  const auto path = launchMarkerPath(dataDir);
  if (path.empty()) return false;
  std::error_code ec;
  return std::filesystem::remove(path, ec) && !ec;
}

SafeModeState safeModeOnLoad(Config &config,
                             const std::filesystem::path &configPath,
                             const std::filesystem::path &dataDir) {
  SafeModeState state;
  if (dataDir.empty()) return state;

  const auto previousMarker = readLaunchMarker(dataDir);
  if (previousMarker.has_value()) {
    state.active = true;
    state.reason = formatSafeModeReason(*previousMarker);
    state.canRestore = savePreviousSnapshot(configPath, config);
    config = makeSafeConfig(config);
    if (!configPath.empty() && !saveConfig(configPath, config)) {
      logWarn("safemode: could not write reset settings to %s", configPath.c_str());
    }
    logWarn("safemode: previous launch marker found (%s); starting in SAFE MODE (restore=%s)",
            state.reason.c_str(), state.canRestore ? "yes" : "no");
  }

  if (!writeLaunchMarker(dataDir, config, state.active)) {
    logWarn("safemode: could not write %s", launchMarkerPath(dataDir).c_str());
  }
  return state;
}

SafeModeState safeModeOnWatchdog(Config &config,
                                 const std::filesystem::path &configPath,
                                 const std::filesystem::path &dataDir,
                                 std::string_view reason) {
  SafeModeState state;
  state.active = true;
  state.watchdogTriggered = true;
  state.reason = std::string(reason);
  state.canRestore = savePreviousSnapshot(configPath, config);
  config = makeSafeConfig(config);
  if (!configPath.empty() && !saveConfig(configPath, config)) {
    logWarn("safemode: watchdog could not write reset settings to %s", configPath.c_str());
  }
  (void)dataDir;
  return state;
}

bool restorePreviousSettings(const std::filesystem::path &configPath,
                             const std::filesystem::path &dataDir,
                             Config &restoredOut) {
  const auto prevPath = previousConfigPath(configPath);
  if (!fileExists(prevPath)) return false;

  std::string warning;
  const Config restored = loadConfigFile(prevPath, &warning);
  if (!warning.empty()) {
    logWarn("safemode: previous.json warning: %s", warning.c_str());
    if (warning.find("malformed") != std::string::npos ||
        warning.find("not a JSON object") != std::string::npos ||
        warning.find("empty config") != std::string::npos ||
        warning.find("not found") != std::string::npos) {
      return false;
    }
  }
  if (!saveConfig(configPath, restored)) return false;

  std::error_code ec;
  std::filesystem::remove(prevPath, ec);
  clearLaunchMarker(dataDir);
  restoredOut = restored;
  return true;
}

void SafeModeWatchdog::start(const Config &activeConfig,
                             FrameReader readFrames,
                             MarkerClearFn onMarkerClear,
                             TripFn onTrip,
                             std::chrono::milliseconds pollInterval,
                             uint64_t clearFrames,
                             int64_t timeoutMs,
                             SourceReader hasFrameSource,
                             int64_t noSourceClearMs) {
  stop();
  if (!readFrames) return;
  const uint64_t initialFrames = readFrames();
  {
    std::lock_guard lock(mMutex);
    mReadFrames = std::move(readFrames);
    mOnMarkerClear = std::move(onMarkerClear);
    mOnTrip = std::move(onTrip);
    mHasFrameSource = std::move(hasFrameSource);
    mTracker.reset(steadyNowMs(), initialFrames, hasActiveFeatures(activeConfig),
                   describeActiveFeatures(activeConfig), clearFrames, timeoutMs, noSourceClearMs);
    mRunning = true;
  }
  mWorker = std::thread(&SafeModeWatchdog::run, this, pollInterval);
}

void SafeModeWatchdog::stop() {
  {
    std::lock_guard lock(mMutex);
    mRunning = false;
    mWake.notify_all();
  }
  if (mWorker.joinable()) mWorker.join();
}

void SafeModeWatchdog::run(std::chrono::milliseconds pollInterval) {
  std::unique_lock lock(mMutex);
  while (mRunning) {
    if (mWake.wait_for(lock, pollInterval, [this] { return !mRunning; })) {
      break;
    }
    auto reader = mReadFrames;
    auto sourceReader = mHasFrameSource;
    lock.unlock();
    const uint64_t frames = reader ? reader() : 0;
    const bool frameSource = !sourceReader || sourceReader();
    const int64_t nowMs = steadyNowMs();
    lock.lock();
    if (!mRunning) break;

    const WatchdogAction action = mTracker.tick(nowMs, frames, frameSource);
    auto clearFn = action.clearMarker ? mOnMarkerClear : MarkerClearFn{};
    auto tripFn = action.tripWatchdog ? mOnTrip : TripFn{};
    const bool done = mTracker.markerCleared() && (!mTracker.activeFeatures() || mTracker.tripped());

    lock.unlock();
    if (clearFn) clearFn();
    if (tripFn) tripFn(action.reason);
    lock.lock();

    if (done) {
      mRunning = false;
      break;
    }
  }
}

}  // namespace wyvern

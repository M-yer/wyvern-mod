#pragma once

#include "loader/config.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

namespace wyvern {

inline constexpr uint64_t kSafeModeClearFrames = 120;
inline constexpr int64_t kWatchdogTimeoutMs = 10'000;
// With no frame counter hooked (gl + Boost off + Measure off), a launch that stays alive this long is healthy.
inline constexpr int64_t kNoFrameSourceClearMs = 30'000;

struct LaunchMarker {
  std::string timestamp;
  int64_t epochMs = 0;
  std::string features;
  bool safeMode = false;
};

struct SafeModeState {
  bool active = false;
  bool watchdogTriggered = false;
  bool canRestore = false;
  bool restored = false;
  std::string reason;
};

struct WatchdogAction {
  bool clearMarker = false;
  bool tripWatchdog = false;
  std::string reason;
};

// Pure helpers (host-testable, no GL).
bool hasActiveFeatures(const Config &cfg);
Config makeSafeConfig(const Config &cfg);
std::string describeActiveFeatures(const Config &cfg);
std::string formatLaunchMarker(const LaunchMarker &marker);
LaunchMarker parseLaunchMarker(std::string_view text);
std::string formatSafeModeReason(const LaunchMarker &previous);
std::string formatSafeModeBanner(const SafeModeState &state, bool chinese = false);

std::filesystem::path launchMarkerPath(const std::filesystem::path &dataDir);
std::filesystem::path previousConfigPath(const std::filesystem::path &configPath);

// Pure state machine for frame-based marker clearing and the launch-window stall watchdog (10 s, until the marker clears).
// frameSource: a hook that counts presented frames is installed. Without one the marker
// clears after noSourceClearMs of uptime and the stall detector stays off. The stall
// detector only arms after the first counted frame (menus/loading before rendering are fine).
class WatchdogTracker {
public:
  void reset(int64_t startMs, uint64_t initialFrames, bool activeFeatures,
             std::string activeSummary = {},
             uint64_t clearFrames = kSafeModeClearFrames,
             int64_t timeoutMs = kWatchdogTimeoutMs,
             int64_t noSourceClearMs = kNoFrameSourceClearMs);

  WatchdogAction tick(int64_t nowMs, uint64_t totalFrames, bool frameSource = true);

  bool markerCleared() const { return mMarkerCleared; }
  bool tripped() const { return mTripped; }
  uint64_t healthyFrames() const { return mHealthyFrames; }
  bool activeFeatures() const { return mActiveFeatures; }

private:
  int64_t mStartMs = 0;
  int64_t mNoSourceClearMs = kNoFrameSourceClearMs;
  int64_t mLastTickMs = 0;
  int64_t mLastProgressMs = 0;
  uint64_t mLastFrames = 0;
  uint64_t mHealthyFrames = 0;
  uint64_t mClearFrames = kSafeModeClearFrames;
  int64_t mTimeoutMs = kWatchdogTimeoutMs;
  bool mActiveFeatures = false;
  bool mMarkerCleared = false;
  bool mTripped = false;
  std::string mActiveSummary;
};

// Launch marker and safe-mode persistence helpers.
bool writeLaunchMarker(const std::filesystem::path &dataDir, const Config &effective,
                       bool safeMode, int64_t epochMs = 0, std::string timestamp = {});
std::optional<LaunchMarker> readLaunchMarker(const std::filesystem::path &dataDir);
bool clearLaunchMarker(const std::filesystem::path &dataDir);

SafeModeState safeModeOnLoad(Config &config,
                             const std::filesystem::path &configPath,
                             const std::filesystem::path &dataDir);

SafeModeState safeModeOnWatchdog(Config &config,
                                 const std::filesystem::path &configPath,
                                 const std::filesystem::path &dataDir,
                                 std::string_view reason);

bool restorePreviousSettings(const std::filesystem::path &configPath,
                             const std::filesystem::path &dataDir,
                             Config &restoredOut);

class SafeModeWatchdog {
public:
  using FrameReader = std::function<uint64_t()>;
  using MarkerClearFn = std::function<void()>;
  using TripFn = std::function<void(const std::string &reason)>;
  using SourceReader = std::function<bool()>;  // empty = a frame source always exists

  ~SafeModeWatchdog() { stop(); }

  void start(const Config &activeConfig,
             FrameReader readFrames,
             MarkerClearFn onMarkerClear,
             TripFn onTrip,
             std::chrono::milliseconds pollInterval = std::chrono::milliseconds(500),
             uint64_t clearFrames = kSafeModeClearFrames,
             int64_t timeoutMs = kWatchdogTimeoutMs,
             SourceReader hasFrameSource = {},
             int64_t noSourceClearMs = kNoFrameSourceClearMs);
  void stop();

private:
  void run(std::chrono::milliseconds pollInterval);

  std::mutex mMutex;
  std::condition_variable mWake;
  std::thread mWorker;
  bool mRunning = false;
  WatchdogTracker mTracker;
  FrameReader mReadFrames;
  SourceReader mHasFrameSource;
  MarkerClearFn mOnMarkerClear;
  TripFn mOnTrip;
};

}  // namespace wyvern

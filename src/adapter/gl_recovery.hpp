#pragma once

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>

namespace wyvern::adapter {

// Vulkan gets one automatic retry. After a failure the process stays on OpenGL, the next launch tries once
// more, and a second failure keeps OpenGL until the player asks again or installs another build.
class VulkanGuard {
public:
  static constexpr int kMaxFailures = 2;
  static constexpr uint64_t kHealthyFrames = 600;  // presented frames that forgive an earlier failure
  inline static std::string build;                 // a different build gets fresh attempts

  explicit VulkanGuard(const std::filesystem::path &dataDir) {
    if (!dataDir.empty()) path_ = dataDir / "vulkan.state";
  }

  int failures() const {
    std::ifstream in(path_);
    std::string stamp;
    int count = 0;
    return std::getline(in, stamp) && stamp == build && in >> count ? count : 0;
  }
  bool blocked() const { return sessionFailed_ || failures() >= kMaxFailures; }

  // Seen while running: never go back to Vulkan in this process.
  void fail() const {
    if (sessionFailed_) return;
    sessionFailed_ = true;
    noteFailedLaunch();
  }
  // The previous launch died before it was healthy. Written before anything can restart the game.
  void noteFailedLaunch() const {
    if (path_.empty()) return;
    const int count = failures() + 1;
    auto tmp = path_;
    tmp += ".tmp";
    std::error_code ec;
    std::filesystem::create_directories(path_.parent_path(), ec);
    std::ofstream(tmp, std::ios::trunc) << build << '\n' << count << '\n';
    std::filesystem::rename(tmp, path_, ec);
  }
  void healthy() const {
    if (!sessionFailed_ && failures() < kMaxFailures) reset();
  }
  void reset() const {
    std::error_code ec;
    if (!path_.empty()) std::filesystem::remove(path_, ec);
  }
  static void newProcess() { sessionFailed_ = false; }  // host tests

private:
  std::filesystem::path path_;
  inline static bool sessionFailed_ = false;
};

// A renderer that never shows one frame is a black screen, not a routine surface loss. Counts submits
// that had a window, so time spent in the background does not trip it.
class FirstFrameDeadline {
public:
  static constexpr int kMinSubmits = 300;
  static constexpr int64_t kTimeoutNs = 10'000'000'000LL;
  bool expired(int64_t nowNs) {
    if (!submits_) start_ = nowNs;
    return ++submits_ >= kMinSubmits && nowNs - start_ >= kTimeoutNs;
  }

private:
  int submits_ = 0;
  int64_t start_ = 0;
};

// Decides whether a render failure may ask for the sticky "use GL next launch" marker. Surface and
// swapchain errors (app switch, rotation, window churn) are routine: the caller recreates and retries.
class FailurePolicy {
public:
  enum class Action { Retry, UseGl };
  static constexpr int kMaxSameFatal = 3;
  static constexpr int kMaxTransientStreak = 300;  // frames without a single successful present

  static bool isTransient(const char *msg) {
    if (!msg) return false;
    for (const char *t : {"SURFACE_LOST", "OUT_OF_DATE", "SUBOPTIMAL", "NATIVE_WINDOW_IN_USE", "surface extent",
                          "drawable extent"})
      if (std::strstr(msg, t)) return true;
    return false;
  }

  Action onFailure(const char *msg, bool deviceLost = false) {
    const std::string m = msg ? msg : "";
    if (deviceLost || m.find("DEVICE_LOST") != std::string::npos) return Action::UseGl;
    if (isTransient(m.c_str())) return ++transientStreak_ >= kMaxTransientStreak ? Action::UseGl : Action::Retry;
    if (m != lastFatal_) {
      lastFatal_ = m;
      sameFatal_ = 0;
    }
    return ++sameFatal_ >= kMaxSameFatal ? Action::UseGl : Action::Retry;
  }

  void onPresent() { transientStreak_ = 0; }

private:
  std::string lastFatal_;
  int sameFatal_ = 0;
  int transientStreak_ = 0;
};
} // namespace wyvern::adapter

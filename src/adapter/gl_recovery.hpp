#pragma once

#include <filesystem>
#include <cstring>
#include <fstream>
#include <string>

namespace wyvern::adapter {

// After renderer creation, RenderDragon owns the live resource handles. Its device
// removal path creates Noop. Request stock GL at the next safe GLES factory call.
class GlRecovery {
public:
  explicit GlRecovery(const std::filesystem::path &cache) {
    if (!cache.empty()) marker_ = cache / "drawpath-gl-once";
  }

  void request() const {
    pending_ = true;
    if (!marker_.empty()) std::ofstream(marker_, std::ios::app) << "1\n";
  }

  bool consume() const {
    std::error_code ec;
    bool stored = !marker_.empty() && std::filesystem::is_regular_file(marker_, ec);
    if (stored) std::filesystem::remove(marker_, ec);
    bool result = stored || pending_;
    pending_ = false;
    return result;
  }

private:
  std::filesystem::path marker_;
  inline static bool pending_ = false;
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

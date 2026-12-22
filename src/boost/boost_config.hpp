#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace wyvern::boost {

inline constexpr int kMinAllowedRenderScale = 50;
inline constexpr int kMaxAllowedRenderScale = 100;
inline constexpr int kDefaultRenderScale = 100;
inline constexpr int kDefaultMinScale = 55;
inline constexpr int kDefaultFpsCap = 60;
inline constexpr int kMinNonZeroFpsCap = 15;
inline constexpr int kMaxFpsCap = 240;

struct BoostConfig {
  void *javaVm = nullptr;
  bool turbo = false;
  bool vulkan = false;  // Runtime only. Vulkan counts its own presents.
  std::filesystem::path directory;
  int renderScale = kDefaultRenderScale;  // 50..100 (default 100%, native)
  bool adaptive = true;                   // thermal headroom quality ladder
  int minScale = kDefaultMinScale;        // 50..renderScale (default 55%)
  int fpsCap = kDefaultFpsCap;            // 0 = uncapped, else 15..240 (default 60)
  bool adpf = true;                       // APerformanceHint + AThermal + GameManager
};

// Parses data/boost.json text. Clamps out-of-range values and falls back to defaults on malformed JSON.
BoostConfig parseBoostConfigJson(std::string_view jsonText, std::string *warningOut = nullptr);

// Serializes BoostConfig as readable JSON (used for first-run default file generation).
std::string serializeBoostConfigJson(const BoostConfig &cfg);

// Resolves configDir into <configDir>/data/boost.json (or <configDir>/boost.json if configDir ends with "data").
std::filesystem::path resolveBoostConfigPath(std::string_view configDir);

// Loads data/boost.json from path. Returns defaults if missing or invalid.
BoostConfig loadBoostConfigFile(const std::filesystem::path &path, std::string *warningOut = nullptr);

}  // namespace wyvern::boost

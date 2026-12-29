#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace wyvern {

enum class RendererMode {
  Gl,
  GlTurbo,
  Proxy,
  Vulkan,
  VulkanClear,
};

const char *rendererModeName(RendererMode mode);

struct Config {
  RendererMode renderer = RendererMode::Vulkan;
  int renderScale = 100;
  int sharpening = 0;
  uint32_t logFirstCallsPerSlot = 3;
  // Guarded Frame::numRenderItems read (backed by src/abi/rd_1_26_70.h).
  bool readFrameItemCount = false;
  // Optional Vulkan tier cap (1 = Tier1/1.1, 2 = Tier2/1.2, 3 = Tier3/1.3).
  uint32_t vulkanMaxTier = 3;
  bool boostEnabled = true;
  bool showFps = false;
  // Report Vulkan failures to the game without requesting GL recovery.
  bool strictVulkan = false;
  bool measure = false;
  // Present without waiting for the display refresh (MAILBOX or IMMEDIATE).
  bool uncapFps = false;
  // Load custom .material.bin overrides from <dataDir>/shaders/renderer/materials/.
  bool customShaders = false;
  // Game-side CPU optimizations (clean-room hooks; safe lossless opts default ON, visual opts OFF).
  bool optTerrainMasks = true;
  bool optMaterialCache = true;
  bool optChunkSort = true;
  bool optHideParticles = false;
  bool optHideClouds = false;
  bool optHideWeather = false;
  bool optHideShadows = false;
  bool optPauseTexAnim = false;
  int optEntityCullDist = 0;  // 0 = off, 1..128 blocks
  bool turboHeat = false;
  bool turboUpscale = false;
  bool turboFoveation = false;
  bool turboInvalidate = false;
  std::string turboCap = "off";
};

struct Toggle {
  const char *key, *title;
  bool Config::*field;
};
inline constexpr Toggle toggles[] = {
    {"boost", "Boost", &Config::boostEnabled},
    {"showFps", "Show FPS", &Config::showFps},
    {"strictVulkan", "Strict Vulkan (no GL fallback)", &Config::strictVulkan},
    {"measure", "Measure frame times", &Config::measure},
    {"uncapFps", "Uncap FPS", &Config::uncapFps},
    {"customShaders", "Custom shaders", &Config::customShaders},
    {"optTerrainMasks", "Fast terrain layer masks", &Config::optTerrainMasks},
    {"optMaterialCache", "Terrain material lookup cache", &Config::optMaterialCache},
    {"optChunkSort", "Fast visible chunk sorting", &Config::optChunkSort},
    {"optHideParticles", "Hide particles", &Config::optHideParticles},
    {"optHideClouds", "Hide clouds", &Config::optHideClouds},
    {"optHideWeather", "Hide rain and snow", &Config::optHideWeather},
    {"optHideShadows", "Hide actor shadows", &Config::optHideShadows},
    {"optPauseTexAnim", "Pause animated textures", &Config::optPauseTexAnim},
    {"turboHeat", "Adapt scale and cap to heat", &Config::turboHeat},
    {"turboUpscale", "Upscale 3D world", &Config::turboUpscale},
    {"turboFoveation", "Foveated world (Adreno)", &Config::turboFoveation},
    {"turboInvalidate", "Discard finished depth and stencil", &Config::turboInvalidate}};
inline constexpr const char *caps[] = {"off", "30", "45", "60", "display"};

Config parseConfigJson(std::string_view jsonText, std::string *warningOut = nullptr);
Config loadConfigFile(const std::filesystem::path &path, std::string *warningOut = nullptr);

bool saveConfig(const std::filesystem::path &path, const Config &config);
Config loadSettings(const std::filesystem::path &path, const std::filesystem::path &dataDir,
                    std::string &warning);

}  // namespace wyvern

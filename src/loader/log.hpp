#pragma once

#include "config.hpp"

namespace wyvern {

void logInit(const std::filesystem::path &filePath);
void logShutdown();
void logFlush();

[[gnu::format(printf, 1, 2)]] void logInfo(const char *fmt, ...);
[[gnu::format(printf, 1, 2)]] void logWarn(const char *fmt, ...);
[[gnu::format(printf, 1, 2)]] void logError(const char *fmt, ...);

inline void logConfig(const Config &config) {
  logInfo("config: renderer=%s vulkanMaxTier=%u boost=%s renderScale=%d%% sharpening=%d%% logFirstCallsPerSlot=%u readFrameItemCount=%s customShaders=%s",
          rendererModeName(config.renderer), config.vulkanMaxTier,
          config.boostEnabled ? "on" : "off", config.renderScale, config.sharpening,
          config.logFirstCallsPerSlot,
          config.readFrameItemCount ? "true" : "false",
          config.customShaders ? "on" : "off");
}

}  // namespace wyvern

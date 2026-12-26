#pragma once

#include "status.hpp"

namespace wyvern {

struct FpsStats {
  double current = 0, low = 0, high = 0, seconds = 0;
  uint64_t total = 0;
  void sample(uint64_t frames, double elapsed);
  std::string summary(bool chinese = false) const;
};

struct Device {
  std::string model = "Unknown", android = "Unknown", gpu = "Unknown", vulkan = "Unavailable";
  unsigned tier = 0;
};

Device probeDevice();
std::string saveLog(const std::filesystem::path &dataDir, const std::filesystem::path &downloads,
                    const Device &device, const status::Snapshot &live, const FpsStats &fps,
                    bool chinese = false);

}  // namespace wyvern

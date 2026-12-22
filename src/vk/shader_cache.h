#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace wyvern::vk {

// Compute a deterministic 64-bit FNV-1a hash.
uint64_t hashBytes64(const void *data, size_t size, uint64_t seed = 0xcbf29ce484222325ULL);
uint64_t hashString64(const std::string &s, uint64_t seed = 0xcbf29ce484222325ULL);

// Formats a canonical driver ID string from Vulkan physical device properties.
std::string makeDriverId(uint32_t vendorId, uint32_t deviceId, uint32_t driverVersion, uint32_t apiVersion);

struct ShaderCacheStats {
  uint64_t hits = 0;
  uint64_t misses = 0;
  uint64_t stores = 0;
  uint64_t corruptDrops = 0;
};

// Persistent disk cache for compiled SPIR-V shaders, keyed by (blob hash + driver id + schema version).
class ShaderDiskCache {
public:
  static constexpr uint32_t kSchemaVersion = 6; // Relaxed-precision SPIR-V (mediump kept); old fp32 entries dropped. v5: Pre-rotation specialization for gl_Position, gl_FragCoord and derivatives.

  ShaderDiskCache() = default;
  explicit ShaderDiskCache(std::string cacheDir, std::string driverId);

  void configure(std::string cacheDir, std::string driverId);
  bool isEnabled() const { return !cacheDir_.empty(); }
  const std::string &cacheDir() const { return cacheDir_; }
  const std::string &driverId() const { return driverId_; }

  // Computes the cache file path for a given raw bgfx shader blob.
  std::string entryPath(uint64_t blobHash) const;

  // Looks up cached SPIR-V words for (blobHash, driverId). Returns false on miss or corruption.
  bool lookup(uint64_t blobHash, std::vector<uint32_t> &outSpirv);

  // Atomically stores SPIR-V words for (blobHash, driverId).
  bool store(uint64_t blobHash, const std::vector<uint32_t> &spirv);

  ShaderCacheStats stats() const;

private:
  std::string cacheDir_;
  std::string driverId_;
  uint64_t driverHash_ = 0;
  std::atomic<uint64_t> hits_{0};
  std::atomic<uint64_t> misses_{0};
  std::atomic<uint64_t> stores_{0};
  std::atomic<uint64_t> corruptDrops_{0};
};

}  // namespace wyvern::vk

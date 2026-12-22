#include "shader_cache.h"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <iomanip>
#include <sys/stat.h>
#include <unistd.h>

namespace wyvern::vk {
namespace {

constexpr uint32_t kCacheMagic = 0x43565957u;  // "WYVC"
constexpr uint32_t kSpirvMagic = 0x07230203u;

struct CacheFileHeader {
  uint32_t magic;
  uint32_t schemaVersion;
  uint64_t blobHash;
  uint64_t driverHash;
  uint32_t wordCount;
  uint32_t reserved;
  uint64_t payloadChecksum;
};

bool ensureDirRecursive(const std::string &path) {
  if (path.empty()) return false;
  std::string cur;
  size_t i = 0;
  if (path[0] == '/') {
    cur = "/";
    i = 1;
  }
  while (i < path.size()) {
    const size_t slash = path.find('/', i);
    const std::string part = (slash == std::string::npos) ? path.substr(i) : path.substr(i, slash - i);
    if (!part.empty()) {
      if (!cur.empty() && cur.back() != '/') cur.push_back('/');
      cur += part;
      struct stat st{};
      if (stat(cur.c_str(), &st) != 0) {
        if (mkdir(cur.c_str(), 0755) != 0) {
          if (stat(cur.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) return false;
        }
      } else if (!S_ISDIR(st.st_mode)) {
        return false;
      }
    }
    if (slash == std::string::npos) break;
    i = slash + 1;
  }
  return true;
}

std::string hex64(uint64_t v) {
  std::ostringstream oss;
  oss << std::hex << std::setfill('0') << std::setw(16) << v;
  return oss.str();
}

std::atomic<uint64_t> gTmpSeq{0};

}  // namespace

uint64_t hashBytes64(const void *data, size_t size, uint64_t seed) {
  uint64_t h = seed;
  const auto *bytes = static_cast<const uint8_t *>(data);
  for (size_t i = 0; i < size; ++i) {
    h ^= static_cast<uint64_t>(bytes[i]);
    h *= 0x100000001b3ULL;
  }
  return h;
}

uint64_t hashString64(const std::string &s, uint64_t seed) {
  return hashBytes64(s.data(), s.size(), seed);
}

std::string makeDriverId(uint32_t vendorId, uint32_t deviceId, uint32_t driverVersion, uint32_t apiVersion) {
  std::ostringstream oss;
  oss << "vk_" << std::hex << vendorId << "_" << deviceId << "_" << driverVersion << "_" << apiVersion;
  return oss.str();
}

ShaderDiskCache::ShaderDiskCache(std::string cacheDir, std::string driverId) {
  configure(std::move(cacheDir), std::move(driverId));
}

void ShaderDiskCache::configure(std::string cacheDir, std::string driverId) {
  cacheDir_ = std::move(cacheDir);
  driverId_ = std::move(driverId);
  driverHash_ = hashString64(driverId_);
}

std::string ShaderDiskCache::entryPath(uint64_t blobHash) const {
  if (cacheDir_.empty()) return {};
  std::string base = cacheDir_;
  while (base.size() > 1 && base.back() == '/') base.pop_back();
  return base + "/v" + std::to_string(kSchemaVersion) + "_" + hex64(driverHash_) + "_" + hex64(blobHash) + ".spvcache";
}

bool ShaderDiskCache::lookup(uint64_t blobHash, std::vector<uint32_t> &outSpirv) {
  outSpirv.clear();
  if (!isEnabled()) {
    misses_.fetch_add(1, std::memory_order_relaxed);
    return false;
  }

  const std::string path = entryPath(blobHash);
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    misses_.fetch_add(1, std::memory_order_relaxed);
    return false;
  }

  CacheFileHeader hdr{};
  in.read(reinterpret_cast<char *>(&hdr), sizeof(hdr));
  if (!in || hdr.magic != kCacheMagic || hdr.schemaVersion != kSchemaVersion || hdr.blobHash != blobHash ||
      hdr.driverHash != driverHash_ || hdr.wordCount < 5 || hdr.wordCount > (4u * 1024u * 1024u)) {
    corruptDrops_.fetch_add(1, std::memory_order_relaxed);
    misses_.fetch_add(1, std::memory_order_relaxed);
    return false;
  }

  std::vector<uint32_t> words(hdr.wordCount);
  in.read(reinterpret_cast<char *>(words.data()), static_cast<std::streamsize>(hdr.wordCount * sizeof(uint32_t)));
  if (!in || words[0] != kSpirvMagic) {
    corruptDrops_.fetch_add(1, std::memory_order_relaxed);
    misses_.fetch_add(1, std::memory_order_relaxed);
    return false;
  }

  // Ensure no unexpected trailing garbage.
  char extra = 0;
  if (in.read(&extra, 1)) {
    corruptDrops_.fetch_add(1, std::memory_order_relaxed);
    misses_.fetch_add(1, std::memory_order_relaxed);
    return false;
  }

  const uint64_t checksum = hashBytes64(words.data(), words.size() * sizeof(uint32_t));
  if (checksum != hdr.payloadChecksum) {
    corruptDrops_.fetch_add(1, std::memory_order_relaxed);
    misses_.fetch_add(1, std::memory_order_relaxed);
    return false;
  }

  outSpirv = std::move(words);
  hits_.fetch_add(1, std::memory_order_relaxed);
  return true;
}

bool ShaderDiskCache::store(uint64_t blobHash, const std::vector<uint32_t> &spirv) {
  if (!isEnabled() || spirv.size() < 5 || spirv[0] != kSpirvMagic) return false;
  if (!ensureDirRecursive(cacheDir_)) return false;

  const std::string finalPath = entryPath(blobHash);
  const std::string tmpPath = finalPath + ".tmp." + std::to_string(getpid()) + "." +
                              std::to_string(gTmpSeq.fetch_add(1, std::memory_order_relaxed));

  CacheFileHeader hdr{};
  hdr.magic = kCacheMagic;
  hdr.schemaVersion = kSchemaVersion;
  hdr.blobHash = blobHash;
  hdr.driverHash = driverHash_;
  hdr.wordCount = static_cast<uint32_t>(spirv.size());
  hdr.reserved = 0;
  hdr.payloadChecksum = hashBytes64(spirv.data(), spirv.size() * sizeof(uint32_t));

  {
    std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(reinterpret_cast<const char *>(&hdr), sizeof(hdr));
    out.write(reinterpret_cast<const char *>(spirv.data()),
              static_cast<std::streamsize>(spirv.size() * sizeof(uint32_t)));
    out.flush();
    if (!out) {
      std::remove(tmpPath.c_str());
      return false;
    }
  }

  if (std::rename(tmpPath.c_str(), finalPath.c_str()) != 0) {
    std::remove(tmpPath.c_str());
    return false;
  }

  stores_.fetch_add(1, std::memory_order_relaxed);
  return true;
}

ShaderCacheStats ShaderDiskCache::stats() const {
  return ShaderCacheStats{
      hits_.load(std::memory_order_relaxed),
      misses_.load(std::memory_order_relaxed),
      stores_.load(std::memory_order_relaxed),
      corruptDrops_.load(std::memory_order_relaxed),
  };
}

}  // namespace wyvern::vk

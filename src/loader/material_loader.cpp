#include "loader/material_loader.hpp"

#include "loader/log.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <link.h>
#include <mutex>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <unordered_map>

#ifdef __ANDROID__
#include <android/asset_manager.h>
#include <dlfcn.h>
#include <pl/memory/Hook.hpp>
#endif

namespace wyvern::materials {
namespace {

constexpr uint8_t kMaterialMagic[8] = {0x1a, 0xda, 0x11, 0x0a, 0x00, 0x00, 0x00, 0x00};
constexpr std::string_view kMaterialDefName = "RenderDragon.CompiledMaterialDefinition";
constexpr std::string_view kMaterialsPrefix = "renderer/materials/";
constexpr std::string_view kMaterialSuffix = ".material.bin";

uint32_t readU32Le(const uint8_t *p) {
  return static_cast<uint32_t>(p[0]) |
         (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t readU64Le(const uint8_t *p) {
  return static_cast<uint64_t>(readU32Le(p)) |
         (static_cast<uint64_t>(readU32Le(p + 4)) << 32);
}

std::string toLowerAscii(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s) {
    out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  return out;
}

std::string_view baseName(std::string_view path) {
  const size_t slash = path.find_last_of("/\\");
  return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

}  // namespace

std::optional<std::string> matchMaterialAssetPath(std::string_view assetPath) {
  while (assetPath.starts_with("./") || assetPath.starts_with("/")) {
    assetPath.remove_prefix(assetPath.starts_with("./") ? 2 : 1);
  }
  if (assetPath.starts_with("assets/")) {
    assetPath.remove_prefix(7);
  }
  if (!assetPath.starts_with(kMaterialsPrefix)) {
    return std::nullopt;
  }
  const std::string_view name = assetPath.substr(kMaterialsPrefix.size());
  if (name.size() <= kMaterialSuffix.size() || !name.ends_with(kMaterialSuffix)) {
    return std::nullopt;
  }
  if (name.find('/') != std::string_view::npos ||
      name.find('\\') != std::string_view::npos ||
      name.find("..") != std::string_view::npos ||
      name.find('\0') != std::string_view::npos) {
    return std::nullopt;
  }
  return std::string(name);
}

bool validateMaterialBin(const uint8_t *data, size_t size, std::string &reasonOut) {
  reasonOut.clear();
  if (!data || size == 0) {
    reasonOut = "empty file";
    return false;
  }
  if (size > kMaxMaterialBinBytes) {
    reasonOut = "exceeds 64 MiB limit";
    return false;
  }
  // 8B magic + 4B defName len + 39B defName + 8B version + 4B encoding = 63B minimum.
  constexpr size_t kMinHeader = 8 + 4 + kMaterialDefName.size() + 8 + 4;
  if (size < kMinHeader) {
    reasonOut = "file too small (" + std::to_string(size) + " bytes)";
    return false;
  }
  if (std::memcmp(data, kMaterialMagic, sizeof(kMaterialMagic)) != 0) {
    reasonOut = "bad header magic";
    return false;
  }
  const uint32_t nameLen = readU32Le(data + 8);
  if (nameLen != kMaterialDefName.size() ||
      std::memcmp(data + 12, kMaterialDefName.data(), kMaterialDefName.size()) != 0) {
    reasonOut = "unexpected material definition header";
    return false;
  }
  const size_t verOffset = 12 + kMaterialDefName.size();
  const uint64_t version = readU64Le(data + verOffset);
  if (version != kExpectedMaterialVersion) {
    reasonOut = "unsupported format version " + std::to_string(version) +
                " (expected " + std::to_string(kExpectedMaterialVersion) + ")";
    return false;
  }
  const size_t encOffset = verOffset + 8;
  const std::string_view encoding(reinterpret_cast<const char *>(data + encOffset), 4);
  if (encoding == "ENON") {
    if (size < kMinHeader + sizeof(kMaterialMagic) ||
        std::memcmp(data + size - sizeof(kMaterialMagic), kMaterialMagic, sizeof(kMaterialMagic)) != 0) {
      reasonOut = "missing or truncated ENON trailer";
      return false;
    }
    reasonOut = "v26 ENON";
    return true;
  }
  if (encoding == "LPMS") {
    size_t pos = encOffset + 4;
    auto readFieldLen = [&](uint32_t &lenOut) -> bool {
      if (pos + 4 > size) return false;
      lenOut = readU32Le(data + pos);
      pos += 4;
      if (lenOut > size - pos) return false;
      pos += lenOut;
      return true;
    };
    uint32_t keyLen = 0, ivLen = 0, payloadLen = 0;
    if (!readFieldLen(keyLen) || !readFieldLen(ivLen) || !readFieldLen(payloadLen) ||
        (keyLen != 16 && keyLen != 24 && keyLen != 32) || ivLen < 12 || payloadLen == 0 ||
        pos != size) {
      reasonOut = "malformed or truncated LPMS container";
      return false;
    }
    reasonOut = "v26 LPMS";
    return true;
  }
  reasonOut = "unsupported material encoding";
  return false;
}

std::string detectConflictingLoaderName(const std::vector<std::string> &loadedLibraries) {
  for (const auto &entry : loadedLibraries) {
    const std::string_view base = baseName(entry);
    if (base.empty()) continue;
    const std::string lower = toLowerAscii(base);
    if (lower.find("wyvern") != std::string::npos) continue;
    if (lower.find("mtbinloader") != std::string::npos ||
        lower.find("materialbinloader") != std::string::npos ||
        lower.find("libmbl2") != std::string::npos ||
        lower.starts_with("mbl2.") ||
        lower.starts_with("mbl2_") ||
        lower.starts_with("mbl2-")) {
      return std::string(base);
    }
  }
  return {};
}

std::vector<std::string> enumerateLoadedLibraries() {
  std::vector<std::string> libs;
  dl_iterate_phdr(
      [](dl_phdr_info *info, size_t, void *ctx) -> int {
        if (info && info->dlpi_name && info->dlpi_name[0] != '\0') {
          static_cast<std::vector<std::string> *>(ctx)->emplace_back(info->dlpi_name);
        }
        return 0;
      },
      &libs);
  return libs;
}

std::string detectConflictingLoader() {
  return detectConflictingLoaderName(enumerateLoadedLibraries());
}

int VirtualAsset::read(void *buf, size_t count) {
  if (count == 0 || pos >= data.size()) return 0;
  if (!buf) return -1;
  const size_t avail = data.size() - pos;
  const size_t n = std::min({count, avail, static_cast<size_t>(INT_MAX)});
  std::memcpy(buf, data.data() + pos, n);
  pos += n;
  return static_cast<int>(n);
}

int64_t VirtualAsset::seek(int64_t offset, int whence) {
  int64_t base = 0;
  const int64_t len = static_cast<int64_t>(data.size());
  switch (whence) {
    case SEEK_SET: base = 0; break;
    case SEEK_CUR: base = static_cast<int64_t>(pos); break;
    case SEEK_END: base = len; break;
    default: return -1;
  }
  if ((offset > 0 && base > INT64_MAX - offset) ||
      (offset < 0 && base < INT64_MIN - offset)) {
    return -1;
  }
  const int64_t target = base + offset;
  if (target < 0 || target > len) return -1;
  pos = static_cast<size_t>(target);
  return target;
}

int64_t VirtualAsset::length() const {
  return static_cast<int64_t>(data.size());
}

int64_t VirtualAsset::remaining() const {
  return static_cast<int64_t>(data.size() - pos);
}

const void *VirtualAsset::buffer() const {
  return data.empty() ? nullptr : data.data();
}

int VirtualAsset::openFd(int64_t *outStart, int64_t *outLength) const {
  if (diskPath.empty()) return -1;
  const int fd = ::open(diskPath.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return -1;
  struct stat st{};
  if (::fstat(fd, &st) != 0 || static_cast<uint64_t>(st.st_size) != data.size()) {
    ::close(fd);
    return -1;
  }
  if (outStart) *outStart = 0;
  if (outLength) *outLength = static_cast<int64_t>(data.size());
  return fd;
}

LoadOutcome tryLoadCustomMaterial(const std::filesystem::path &dataDir, std::string_view assetPath) {
  LoadOutcome out;
  if (dataDir.empty()) return out;
  const auto matched = matchMaterialAssetPath(assetPath);
  if (!matched) return out;

  out.materialName = *matched;
  const auto overridePath = dataDir / "shaders" / "renderer" / "materials" / *matched;
  std::error_code ec;
  if (!std::filesystem::exists(overridePath, ec) || ec) {
    return out;
  }
  if (!std::filesystem::is_regular_file(overridePath, ec) || ec) {
    out.status = LoadOutcome::Status::Rejected;
    out.reason = "not a regular file";
    logWarn("material-loader: %s size=0 rejected (%s); using stock",
            out.materialName.c_str(), out.reason.c_str());
    logFlush();
    return out;
  }

  const uintmax_t fileSize = std::filesystem::file_size(overridePath, ec);
  if (ec) {
    out.status = LoadOutcome::Status::Rejected;
    out.reason = "cannot stat file: " + ec.message();
    logWarn("material-loader: %s size=0 rejected (%s); using stock",
            out.materialName.c_str(), out.reason.c_str());
    logFlush();
    return out;
  }
  out.size = static_cast<size_t>(fileSize);
  if (fileSize == 0 || fileSize > kMaxMaterialBinBytes) {
    out.status = LoadOutcome::Status::Rejected;
    out.reason = fileSize == 0 ? "empty file" : "exceeds 64 MiB limit";
    logWarn("material-loader: %s size=%zu rejected (%s); using stock",
            out.materialName.c_str(), out.size, out.reason.c_str());
    logFlush();
    return out;
  }

  std::ifstream in(overridePath, std::ios::binary);
  if (!in.is_open()) {
    out.status = LoadOutcome::Status::Rejected;
    out.reason = "cannot open file";
    logWarn("material-loader: %s size=%zu rejected (%s); using stock",
            out.materialName.c_str(), out.size, out.reason.c_str());
    logFlush();
    return out;
  }
  std::vector<uint8_t> bytes(static_cast<size_t>(fileSize));
  if (!in.read(reinterpret_cast<char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()))) {
    out.status = LoadOutcome::Status::Rejected;
    out.reason = "short read";
    logWarn("material-loader: %s size=%zu rejected (%s); using stock",
            out.materialName.c_str(), out.size, out.reason.c_str());
    logFlush();
    return out;
  }

  std::string reason;
  if (!validateMaterialBin(bytes.data(), bytes.size(), reason)) {
    out.status = LoadOutcome::Status::Rejected;
    out.reason = std::move(reason);
    logWarn("material-loader: %s size=%zu rejected (%s); using stock",
            out.materialName.c_str(), out.size, out.reason.c_str());
    logFlush();
    return out;
  }

  auto asset = std::make_unique<VirtualAsset>();
  asset->data = std::move(bytes);
  asset->diskPath = overridePath;
  out.status = LoadOutcome::Status::Accepted;
  out.reason = std::move(reason);
  out.asset = std::move(asset);
  logInfo("material-loader: %s size=%zu accepted (%s)",
          out.materialName.c_str(), out.size, out.reason.c_str());
  logFlush();
  return out;
}

#ifdef __ANDROID__
namespace {

using OpenFn = AAsset *(*)(AAssetManager *, const char *, int);
using ReadFn = int (*)(AAsset *, void *, size_t);
using CloseFn = void (*)(AAsset *);
using GetLengthFn = off_t (*)(AAsset *);
using GetLength64Fn = off64_t (*)(AAsset *);
using GetRemainingFn = off_t (*)(AAsset *);
using GetRemaining64Fn = off64_t (*)(AAsset *);
using SeekFn = off_t (*)(AAsset *, off_t, int);
using Seek64Fn = off64_t (*)(AAsset *, off64_t, int);
using GetBufferFn = const void *(*)(AAsset *);
using OpenFdFn = int (*)(AAsset *, off_t *, off_t *);
using OpenFd64Fn = int (*)(AAsset *, off64_t *, off64_t *);
using IsAllocatedFn = int (*)(AAsset *);

struct HookSlot {
  pl::memory::FuncPtr chain{};
  pl::memory::HookHandle handle;
  std::atomic<void *> orig{nullptr};

  void reset() {
    handle.reset();
    orig.store(nullptr, std::memory_order_release);
    chain = nullptr;
  }
};

struct LoaderState {
  std::mutex lifecycleMutex;
  std::mutex assetsMutex;
  std::filesystem::path dataDir;
  std::atomic<bool> enabled{false};
  std::atomic<bool> conflictCheckedAtOpen{false};
  std::atomic<size_t> activeAssets{0};
  std::unordered_map<const AAsset *, std::unique_ptr<VirtualAsset>> assets;

  HookSlot open;
  HookSlot read;
  HookSlot close;
  HookSlot getLength;
  HookSlot getLength64;
  HookSlot getRemaining;
  HookSlot getRemaining64;
  HookSlot seek;
  HookSlot seek64;
  HookSlot getBuffer;
  HookSlot openFd;
  HookSlot openFd64;
  HookSlot isAllocated;

  void resetAllHooksLocked() {
    isAllocated.reset();
    openFd64.reset();
    openFd.reset();
    getBuffer.reset();
    seek64.reset();
    seek.reset();
    getRemaining64.reset();
    getRemaining.reset();
    getLength64.reset();
    getLength.reset();
    close.reset();
    read.reset();
    open.reset();
  }
};

LoaderState gLoader;

bool installSlot(void *lib, const char *name, void *detour, HookSlot &slot) {
  void *sym = dlsym(lib, name);
  if (!sym) {
    logError("material-loader: missing NDK symbol %s", name);
    return false;
  }
  slot.handle = pl::memory::HookHandle(
      sym, detour, &slot.chain, pl::memory::HookPriority::Normal);
  if (!slot.handle.installed() || !slot.chain) {
    logError("material-loader: failed to hook %s at %p", name, sym);
    slot.reset();
    return false;
  }
  slot.orig.store(slot.chain, std::memory_order_release);
  return true;
}

AAsset *openDetour(AAssetManager *mgr, const char *filename, int mode) {
  auto orig = reinterpret_cast<OpenFn>(gLoader.open.orig.load(std::memory_order_acquire));
  if (filename && gLoader.enabled.load(std::memory_order_acquire)) {
    if (matchMaterialAssetPath(filename).has_value()) {
      // Re-check once at first material open in case another loader loaded after Wyvern.
      if (!gLoader.conflictCheckedAtOpen.exchange(true, std::memory_order_acq_rel)) {
        const std::string conflict = detectConflictingLoader();
        if (!conflict.empty()) {
          gLoader.enabled.store(false, std::memory_order_release);
          logWarn("material-loader: conflicting shader loader detected (%s) at load time; staying off",
                  conflict.c_str());
          logFlush();
          return orig ? orig(mgr, filename, mode) : nullptr;
        }
      }
      if (gLoader.enabled.load(std::memory_order_acquire)) {
        auto outcome = tryLoadCustomMaterial(gLoader.dataDir, filename);
        if (outcome.status == LoadOutcome::Status::Accepted && outcome.asset) {
          const auto *key = reinterpret_cast<const AAsset *>(outcome.asset.get());
          {
            std::lock_guard lock(gLoader.assetsMutex);
            gLoader.assets.emplace(key, std::move(outcome.asset));
            gLoader.activeAssets.fetch_add(1, std::memory_order_release);
          }
          return const_cast<AAsset *>(key);
        }
      }
    }
  }
  return orig ? orig(mgr, filename, mode) : nullptr;
}

int readDetour(AAsset *asset, void *buf, size_t count) {
  if (asset && gLoader.activeAssets.load(std::memory_order_acquire) > 0) {
    std::lock_guard lock(gLoader.assetsMutex);
    auto it = gLoader.assets.find(asset);
    if (it != gLoader.assets.end()) {
      return it->second->read(buf, count);
    }
  }
  auto orig = reinterpret_cast<ReadFn>(gLoader.read.orig.load(std::memory_order_acquire));
  return orig ? orig(asset, buf, count) : -1;
}

void closeDetour(AAsset *asset) {
  if (asset && gLoader.activeAssets.load(std::memory_order_acquire) > 0) {
    std::lock_guard lock(gLoader.assetsMutex);
    auto it = gLoader.assets.find(asset);
    if (it != gLoader.assets.end()) {
      gLoader.assets.erase(it);
      gLoader.activeAssets.fetch_sub(1, std::memory_order_release);
      return;
    }
  }
  auto orig = reinterpret_cast<CloseFn>(gLoader.close.orig.load(std::memory_order_acquire));
  if (orig) orig(asset);
}

off_t getLengthDetour(AAsset *asset) {
  if (asset && gLoader.activeAssets.load(std::memory_order_acquire) > 0) {
    std::lock_guard lock(gLoader.assetsMutex);
    auto it = gLoader.assets.find(asset);
    if (it != gLoader.assets.end()) {
      return static_cast<off_t>(it->second->length());
    }
  }
  auto orig = reinterpret_cast<GetLengthFn>(gLoader.getLength.orig.load(std::memory_order_acquire));
  return orig ? orig(asset) : 0;
}

off64_t getLength64Detour(AAsset *asset) {
  if (asset && gLoader.activeAssets.load(std::memory_order_acquire) > 0) {
    std::lock_guard lock(gLoader.assetsMutex);
    auto it = gLoader.assets.find(asset);
    if (it != gLoader.assets.end()) {
      return static_cast<off64_t>(it->second->length());
    }
  }
  auto orig = reinterpret_cast<GetLength64Fn>(gLoader.getLength64.orig.load(std::memory_order_acquire));
  return orig ? orig(asset) : 0;
}

off_t getRemainingDetour(AAsset *asset) {
  if (asset && gLoader.activeAssets.load(std::memory_order_acquire) > 0) {
    std::lock_guard lock(gLoader.assetsMutex);
    auto it = gLoader.assets.find(asset);
    if (it != gLoader.assets.end()) {
      return static_cast<off_t>(it->second->remaining());
    }
  }
  auto orig = reinterpret_cast<GetRemainingFn>(gLoader.getRemaining.orig.load(std::memory_order_acquire));
  return orig ? orig(asset) : 0;
}

off64_t getRemaining64Detour(AAsset *asset) {
  if (asset && gLoader.activeAssets.load(std::memory_order_acquire) > 0) {
    std::lock_guard lock(gLoader.assetsMutex);
    auto it = gLoader.assets.find(asset);
    if (it != gLoader.assets.end()) {
      return static_cast<off64_t>(it->second->remaining());
    }
  }
  auto orig = reinterpret_cast<GetRemaining64Fn>(gLoader.getRemaining64.orig.load(std::memory_order_acquire));
  return orig ? orig(asset) : 0;
}

off_t seekDetour(AAsset *asset, off_t offset, int whence) {
  if (asset && gLoader.activeAssets.load(std::memory_order_acquire) > 0) {
    std::lock_guard lock(gLoader.assetsMutex);
    auto it = gLoader.assets.find(asset);
    if (it != gLoader.assets.end()) {
      return static_cast<off_t>(it->second->seek(static_cast<int64_t>(offset), whence));
    }
  }
  auto orig = reinterpret_cast<SeekFn>(gLoader.seek.orig.load(std::memory_order_acquire));
  return orig ? orig(asset, offset, whence) : static_cast<off_t>(-1);
}

off64_t seek64Detour(AAsset *asset, off64_t offset, int whence) {
  if (asset && gLoader.activeAssets.load(std::memory_order_acquire) > 0) {
    std::lock_guard lock(gLoader.assetsMutex);
    auto it = gLoader.assets.find(asset);
    if (it != gLoader.assets.end()) {
      return static_cast<off64_t>(it->second->seek(static_cast<int64_t>(offset), whence));
    }
  }
  auto orig = reinterpret_cast<Seek64Fn>(gLoader.seek64.orig.load(std::memory_order_acquire));
  return orig ? orig(asset, offset, whence) : static_cast<off64_t>(-1);
}

const void *getBufferDetour(AAsset *asset) {
  if (asset && gLoader.activeAssets.load(std::memory_order_acquire) > 0) {
    std::lock_guard lock(gLoader.assetsMutex);
    auto it = gLoader.assets.find(asset);
    if (it != gLoader.assets.end()) {
      return it->second->buffer();
    }
  }
  auto orig = reinterpret_cast<GetBufferFn>(gLoader.getBuffer.orig.load(std::memory_order_acquire));
  return orig ? orig(asset) : nullptr;
}

int openFdDetour(AAsset *asset, off_t *outStart, off_t *outLength) {
  if (asset && gLoader.activeAssets.load(std::memory_order_acquire) > 0) {
    std::lock_guard lock(gLoader.assetsMutex);
    auto it = gLoader.assets.find(asset);
    if (it != gLoader.assets.end()) {
      int64_t start = 0, len = 0;
      const int fd = it->second->openFd(&start, &len);
      if (fd >= 0) {
        if (outStart) *outStart = static_cast<off_t>(start);
        if (outLength) *outLength = static_cast<off_t>(len);
      }
      return fd;
    }
  }
  auto orig = reinterpret_cast<OpenFdFn>(gLoader.openFd.orig.load(std::memory_order_acquire));
  return orig ? orig(asset, outStart, outLength) : -1;
}

int openFd64Detour(AAsset *asset, off64_t *outStart, off64_t *outLength) {
  if (asset && gLoader.activeAssets.load(std::memory_order_acquire) > 0) {
    std::lock_guard lock(gLoader.assetsMutex);
    auto it = gLoader.assets.find(asset);
    if (it != gLoader.assets.end()) {
      int64_t start = 0, len = 0;
      const int fd = it->second->openFd(&start, &len);
      if (fd >= 0) {
        if (outStart) *outStart = static_cast<off64_t>(start);
        if (outLength) *outLength = static_cast<off64_t>(len);
      }
      return fd;
    }
  }
  auto orig = reinterpret_cast<OpenFd64Fn>(gLoader.openFd64.orig.load(std::memory_order_acquire));
  return orig ? orig(asset, outStart, outLength) : -1;
}

int isAllocatedDetour(AAsset *asset) {
  if (asset && gLoader.activeAssets.load(std::memory_order_acquire) > 0) {
    std::lock_guard lock(gLoader.assetsMutex);
    if (gLoader.assets.find(asset) != gLoader.assets.end()) {
      return 1;
    }
  }
  auto orig = reinterpret_cast<IsAllocatedFn>(gLoader.isAllocated.orig.load(std::memory_order_acquire));
  return orig ? orig(asset) : 0;
}

}  // namespace

bool installHooks(const Config &cfg, const std::filesystem::path &dataDir) {
  std::lock_guard lock(gLoader.lifecycleMutex);
  if (!cfg.customShaders) {
    logInfo("material-loader: off (enable 'Custom shaders' in Mod Menu to load overrides from %s)",
            dataDir.empty() ? "<dataDir>/shaders/renderer/materials/"
                            : (dataDir / "shaders" / "renderer" / "materials").c_str());
    return true;
  }
  if (dataDir.empty()) {
    logWarn("material-loader: dataDir unavailable; staying off");
    return false;
  }
  const std::string conflict = detectConflictingLoader();
  if (!conflict.empty()) {
    logWarn("material-loader: conflicting shader loader detected (%s); staying off", conflict.c_str());
    logFlush();
    return false;
  }

  void *lib = dlopen("libandroid.so", RTLD_NOW | RTLD_NOLOAD);
  if (!lib) lib = dlopen("libandroid.so", RTLD_NOW);
  if (!lib) {
    logError("material-loader: cannot open libandroid.so; staying off");
    return false;
  }

  gLoader.dataDir = dataDir;
  gLoader.conflictCheckedAtOpen.store(false, std::memory_order_release);

  const bool ok =
      installSlot(lib, "AAssetManager_open", reinterpret_cast<void *>(&openDetour), gLoader.open) &&
      installSlot(lib, "AAsset_read", reinterpret_cast<void *>(&readDetour), gLoader.read) &&
      installSlot(lib, "AAsset_close", reinterpret_cast<void *>(&closeDetour), gLoader.close) &&
      installSlot(lib, "AAsset_getLength", reinterpret_cast<void *>(&getLengthDetour), gLoader.getLength) &&
      installSlot(lib, "AAsset_getLength64", reinterpret_cast<void *>(&getLength64Detour), gLoader.getLength64) &&
      installSlot(lib, "AAsset_getRemainingLength", reinterpret_cast<void *>(&getRemainingDetour), gLoader.getRemaining) &&
      installSlot(lib, "AAsset_getRemainingLength64", reinterpret_cast<void *>(&getRemaining64Detour), gLoader.getRemaining64) &&
      installSlot(lib, "AAsset_seek", reinterpret_cast<void *>(&seekDetour), gLoader.seek) &&
      installSlot(lib, "AAsset_seek64", reinterpret_cast<void *>(&seek64Detour), gLoader.seek64) &&
      installSlot(lib, "AAsset_getBuffer", reinterpret_cast<void *>(&getBufferDetour), gLoader.getBuffer) &&
      installSlot(lib, "AAsset_openFileDescriptor", reinterpret_cast<void *>(&openFdDetour), gLoader.openFd) &&
      installSlot(lib, "AAsset_openFileDescriptor64", reinterpret_cast<void *>(&openFd64Detour), gLoader.openFd64) &&
      installSlot(lib, "AAsset_isAllocated", reinterpret_cast<void *>(&isAllocatedDetour), gLoader.isAllocated);

  dlclose(lib);
  if (!ok) {
    gLoader.resetAllHooksLocked();
    logError("material-loader: hook installation rolled back; stock materials will be used");
    logFlush();
    return false;
  }

  gLoader.enabled.store(true, std::memory_order_release);
  logInfo("material-loader: active (serving overrides from %s)",
          (dataDir / "shaders" / "renderer" / "materials").c_str());
  logFlush();
  return true;
}

void disableRuntime() {
  gLoader.enabled.store(false, std::memory_order_release);
}

void uninstallHooks() {
  std::lock_guard lock(gLoader.lifecycleMutex);
  gLoader.enabled.store(false, std::memory_order_release);
  gLoader.resetAllHooksLocked();
  std::lock_guard assetsLock(gLoader.assetsMutex);
  gLoader.assets.clear();
  gLoader.activeAssets.store(0, std::memory_order_release);
}

bool isActive() {
  return gLoader.enabled.load(std::memory_order_acquire);
}
#else
namespace {
std::atomic<bool> gHostActive{false};
}

bool installHooks(const Config &cfg, const std::filesystem::path &dataDir) {
  if (!cfg.customShaders || dataDir.empty()) {
    gHostActive.store(false, std::memory_order_release);
    return !cfg.customShaders;
  }
  if (!detectConflictingLoader().empty()) {
    gHostActive.store(false, std::memory_order_release);
    return false;
  }
  gHostActive.store(true, std::memory_order_release);
  return true;
}

void disableRuntime() { gHostActive.store(false, std::memory_order_release); }
void uninstallHooks() { gHostActive.store(false, std::memory_order_release); }
bool isActive() { return gHostActive.load(std::memory_order_acquire); }
#endif

}  // namespace wyvern::materials

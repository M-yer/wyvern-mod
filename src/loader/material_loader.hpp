#pragma once

#include "loader/config.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace wyvern::materials {

inline constexpr uint64_t kExpectedMaterialVersion = 26;
inline constexpr size_t kMaxMaterialBinBytes = 64u * 1024u * 1024u;

// Matches `renderer/materials/<name>.material.bin` (with optional leading `./`, `/`, `assets/`).
// Rejects subdirectories and path traversal segments; returns `<name>.material.bin`.
std::optional<std::string> matchMaterialAssetPath(std::string_view assetPath);

// Validates RenderDragon CompiledMaterialDefinition header magic, definition type,
// format version (v26), and container framing (ENON trailer or LPMS fields).
bool validateMaterialBin(const uint8_t *data, size_t size, std::string &reasonOut);

// Scans a list of loaded shared-object paths for a conflicting material loader
// (e.g. mtbinloader2-levi / mtbinloader2 / MaterialBinLoader). Returns the matched
// library basename, or an empty string if none is found.
std::string detectConflictingLoaderName(const std::vector<std::string> &loadedLibraries);

// Enumerates currently loaded shared libraries via dl_iterate_phdr.
std::vector<std::string> enumerateLoadedLibraries();

// Convenience wrapper: detectConflictingLoaderName(enumerateLoadedLibraries()).
std::string detectConflictingLoader();

// In-memory backing store for an intercepted AAsset handle.
struct VirtualAsset {
  std::vector<uint8_t> data;
  std::filesystem::path diskPath;
  size_t pos = 0;

  int read(void *buf, size_t count);
  int64_t seek(int64_t offset, int whence);
  int64_t length() const;
  int64_t remaining() const;
  const void *buffer() const;
  int openFd(int64_t *outStart, int64_t *outLength) const;
};

struct LoadOutcome {
  enum class Status { NotPresent, Accepted, Rejected };
  Status status = Status::NotPresent;
  std::string materialName;
  size_t size = 0;
  std::string reason;
  std::unique_ptr<VirtualAsset> asset;
};

// Attempts to load and validate `<dataDir>/shaders/renderer/materials/<name>` for `assetPath`.
// Logs one clear status line whenever an override file exists on disk.
LoadOutcome tryLoadCustomMaterial(const std::filesystem::path &dataDir, std::string_view assetPath);

// Installs NDK AAssetManager hooks when `cfg.customShaders` is enabled and no conflicting
// loader is detected. Never uses game-symbol signatures.
bool installHooks(const Config &cfg, const std::filesystem::path &dataDir);

// Stops intercepting new AAssetManager_open calls while keeping any already-open virtual
// assets readable until closed (safe to call from watchdog / runtime shutdown).
void disableRuntime();

// Removes NDK AAssetManager hooks (safe to call on mod disable/unload).
void uninstallHooks();

// Returns true when custom shader interception is currently active.
bool isActive();

}  // namespace wyvern::materials

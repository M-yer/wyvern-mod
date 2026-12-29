#include "loader/log.hpp"
#include "loader/material_loader.hpp"

#include <cassert>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;
using namespace wyvern;
using namespace wyvern::materials;

namespace {

void appendU32Le(std::vector<uint8_t> &buf, uint32_t v) {
  buf.push_back(static_cast<uint8_t>(v & 0xffu));
  buf.push_back(static_cast<uint8_t>((v >> 8) & 0xffu));
  buf.push_back(static_cast<uint8_t>((v >> 16) & 0xffu));
  buf.push_back(static_cast<uint8_t>((v >> 24) & 0xffu));
}

void appendU64Le(std::vector<uint8_t> &buf, uint64_t v) {
  appendU32Le(buf, static_cast<uint32_t>(v & 0xffffffffu));
  appendU32Le(buf, static_cast<uint32_t>(v >> 32));
}

std::vector<uint8_t> makeEnonMaterial(uint64_t version = 26, bool withTrailer = true) {
  constexpr uint8_t kMagic[8] = {0x1a, 0xda, 0x11, 0x0a, 0x00, 0x00, 0x00, 0x00};
  constexpr std::string_view kDef = "RenderDragon.CompiledMaterialDefinition";
  std::vector<uint8_t> buf;
  buf.insert(buf.end(), std::begin(kMagic), std::end(kMagic));
  appendU32Le(buf, static_cast<uint32_t>(kDef.size()));
  buf.insert(buf.end(), kDef.begin(), kDef.end());
  appendU64Le(buf, version);
  buf.insert(buf.end(), {'E', 'N', 'O', 'N'});
  // Minimal empty pass table body.
  buf.push_back(0);
  buf.push_back(0);
  if (withTrailer) {
    buf.insert(buf.end(), std::begin(kMagic), std::end(kMagic));
  }
  return buf;
}

std::vector<uint8_t> makeLpmsMaterial(uint64_t version = 26, uint32_t keyLen = 32,
                                      uint32_t ivLen = 12, uint32_t payloadLen = 16) {
  constexpr uint8_t kMagic[8] = {0x1a, 0xda, 0x11, 0x0a, 0x00, 0x00, 0x00, 0x00};
  constexpr std::string_view kDef = "RenderDragon.CompiledMaterialDefinition";
  std::vector<uint8_t> buf;
  buf.insert(buf.end(), std::begin(kMagic), std::end(kMagic));
  appendU32Le(buf, static_cast<uint32_t>(kDef.size()));
  buf.insert(buf.end(), kDef.begin(), kDef.end());
  appendU64Le(buf, version);
  buf.insert(buf.end(), {'L', 'P', 'M', 'S'});
  appendU32Le(buf, keyLen);
  buf.insert(buf.end(), keyLen, 0x11);
  appendU32Le(buf, ivLen);
  buf.insert(buf.end(), ivLen, 0x22);
  appendU32Le(buf, payloadLen);
  buf.insert(buf.end(), payloadLen, 0x33);
  return buf;
}

std::string readFileText(const fs::path &p) {
  std::ifstream in(p);
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

void writeFileBytes(const fs::path &p, const std::vector<uint8_t> &bytes) {
  fs::create_directories(p.parent_path());
  std::ofstream out(p, std::ios::binary | std::ios::trunc);
  out.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
  assert(out.good());
}

void testPathMatching() {
  assert(matchMaterialAssetPath("renderer/materials/Sky.material.bin") == "Sky.material.bin");
  assert(matchMaterialAssetPath("./renderer/materials/RenderChunk.material.bin") == "RenderChunk.material.bin");
  assert(matchMaterialAssetPath("/renderer/materials/Clouds.material.bin") == "Clouds.material.bin");
  assert(matchMaterialAssetPath("assets/renderer/materials/Stars.material.bin") == "Stars.material.bin");

  assert(!matchMaterialAssetPath("renderer/materials/.material.bin").has_value());
  assert(!matchMaterialAssetPath("renderer/materials/Sky.json").has_value());
  assert(!matchMaterialAssetPath("renderer/materials/sub/Sky.material.bin").has_value());
  assert(!matchMaterialAssetPath("renderer/materials/../Sky.material.bin").has_value());
  assert(!matchMaterialAssetPath("renderer/materials/..Sky.material.bin").has_value());
  assert(!matchMaterialAssetPath("textures/blocks/stone.png").has_value());
  assert(!matchMaterialAssetPath("").has_value());
}

void testValidation() {
  std::string reason;

  // Valid v26 ENON and LPMS.
  const auto enon = makeEnonMaterial(26, true);
  assert(validateMaterialBin(enon.data(), enon.size(), reason));
  assert(reason == "v26 ENON");

  const auto lpms = makeLpmsMaterial(26, 32, 12, 24);
  assert(validateMaterialBin(lpms.data(), lpms.size(), reason));
  assert(reason == "v26 LPMS");

  // Empty & tiny.
  assert(!validateMaterialBin(nullptr, 0, reason));
  assert(reason.find("empty") != std::string::npos);
  assert(!validateMaterialBin(enon.data(), 10, reason));
  assert(reason.find("too small") != std::string::npos);

  // Bad magic.
  auto badMagic = enon;
  badMagic[0] ^= 0xff;
  assert(!validateMaterialBin(badMagic.data(), badMagic.size(), reason));
  assert(reason.find("magic") != std::string::npos);

  // Bad definition name.
  auto badDef = enon;
  badDef[12] = 'X';
  assert(!validateMaterialBin(badDef.data(), badDef.size(), reason));
  assert(reason.find("definition") != std::string::npos);

  // Unsupported format version (v25 / v27).
  const auto v25 = makeEnonMaterial(25, true);
  assert(!validateMaterialBin(v25.data(), v25.size(), reason));
  assert(reason.find("25") != std::string::npos);

  const auto v27 = makeEnonMaterial(27, true);
  assert(!validateMaterialBin(v27.data(), v27.size(), reason));
  assert(reason.find("27") != std::string::npos);

  // Unsupported encoding.
  auto badEnc = enon;
  badEnc[59] = 'Z';
  assert(!validateMaterialBin(badEnc.data(), badEnc.size(), reason));
  assert(reason.find("encoding") != std::string::npos);

  // Truncated ENON trailer.
  const auto noTrailer = makeEnonMaterial(26, false);
  assert(!validateMaterialBin(noTrailer.data(), noTrailer.size(), reason));
  assert(reason.find("trailer") != std::string::npos);

  // Truncated LPMS container / bad key size.
  auto truncLpms = lpms;
  truncLpms.pop_back();
  assert(!validateMaterialBin(truncLpms.data(), truncLpms.size(), reason));
  assert(reason.find("LPMS") != std::string::npos);

  const auto badKeyLpms = makeLpmsMaterial(26, 7, 12, 16);
  assert(!validateMaterialBin(badKeyLpms.data(), badKeyLpms.size(), reason));
  assert(reason.find("LPMS") != std::string::npos);
}

void testConflictDetection() {
  assert(detectConflictingLoaderName({
             "/system/lib64/libandroid.so",
             "/data/app/libminecraftpe.so",
             "/data/user/0/mods/Wyvern/libWyvern.so",
         })
             .empty());

  assert(detectConflictingLoaderName({
             "/data/user/0/mods/Wyvern/libWyvern.so",
             "/data/user/0/mods/mtbinloader2-levi/libmtbinloader2.so",
         }) == "libmtbinloader2.so");

  assert(detectConflictingLoaderName({
             "/data/local/tmp/libMaterialBinLoader.so",
         }) == "libMaterialBinLoader.so");

  assert(detectConflictingLoaderName({
             "/data/local/tmp/libmbl2_arm64.so",
         }) == "libmbl2_arm64.so");
}

void testTryLoadAndVirtualAsset() {
  const fs::path root = "scripts/.build/material-loader-test";
  const fs::path dataDir = root / "data";
  const fs::path matsDir = dataDir / "shaders" / "renderer" / "materials";
  fs::remove_all(root);
  fs::create_directories(matsDir);
  logInit(dataDir / "wyvern.log");

  // Missing override -> NotPresent, no log noise.
  {
    auto res = tryLoadCustomMaterial(dataDir, "renderer/materials/Missing.material.bin");
    assert(res.status == LoadOutcome::Status::NotPresent);
    assert(!res.asset);
  }

  // Valid v26 ENON override -> Accepted + readable VirtualAsset + fd support.
  const auto skyBytes = makeEnonMaterial(26, true);
  writeFileBytes(matsDir / "Sky.material.bin", skyBytes);
  {
    auto res = tryLoadCustomMaterial(dataDir, "renderer/materials/Sky.material.bin");
    assert(res.status == LoadOutcome::Status::Accepted);
    assert(res.materialName == "Sky.material.bin");
    assert(res.size == skyBytes.size());
    assert(res.asset != nullptr);
    assert(res.asset->length() == static_cast<int64_t>(skyBytes.size()));
    assert(res.asset->remaining() == static_cast<int64_t>(skyBytes.size()));
    assert(std::memcmp(res.asset->buffer(), skyBytes.data(), skyBytes.size()) == 0);

    // Chunked read + seek + remaining.
    std::vector<uint8_t> out(skyBytes.size(), 0);
    assert(res.asset->read(out.data(), 16) == 16);
    assert(res.asset->remaining() == static_cast<int64_t>(skyBytes.size() - 16));
    assert(res.asset->seek(0, SEEK_SET) == 0);
    assert(res.asset->seek(-8, SEEK_END) == static_cast<int64_t>(skyBytes.size() - 8));
    assert(res.asset->seek(1000, SEEK_END) == -1);
    assert(res.asset->seek(-1, SEEK_SET) == -1);
    assert(res.asset->seek(0, SEEK_SET) == 0);
    assert(res.asset->read(out.data(), out.size() + 64) == static_cast<int>(skyBytes.size()));
    assert(res.asset->read(out.data(), 1) == 0);
    assert(out == skyBytes);

    // File descriptor handoff.
    int64_t start = -1, len = -1;
    const int fd = res.asset->openFd(&start, &len);
    assert(fd >= 0 && start == 0 && len == static_cast<int64_t>(skyBytes.size()));
    std::vector<uint8_t> fdBytes(skyBytes.size(), 0);
    assert(::read(fd, fdBytes.data(), fdBytes.size()) == static_cast<ssize_t>(skyBytes.size()));
    ::close(fd);
    assert(fdBytes == skyBytes);
  }

  // Bad version override -> Rejected, stock fallback, clear log.
  const auto oldChunk = makeEnonMaterial(25, true);
  writeFileBytes(matsDir / "RenderChunk.material.bin", oldChunk);
  {
    auto res = tryLoadCustomMaterial(dataDir, "renderer/materials/RenderChunk.material.bin");
    assert(res.status == LoadOutcome::Status::Rejected);
    assert(res.materialName == "RenderChunk.material.bin");
    assert(res.size == oldChunk.size());
    assert(!res.asset);
  }

  // Corrupt override -> Rejected, clear log.
  writeFileBytes(matsDir / "Clouds.material.bin", {1, 2, 3, 4});
  {
    auto res = tryLoadCustomMaterial(dataDir, "renderer/materials/Clouds.material.bin");
    assert(res.status == LoadOutcome::Status::Rejected);
    assert(res.size == 4);
    assert(!res.asset);
  }

  logFlush();
  const std::string logText = readFileText(dataDir / "wyvern.log");
  assert(logText.find("Missing.material.bin") == std::string::npos);
  assert(logText.find("material-loader: Sky.material.bin size=" + std::to_string(skyBytes.size()) +
                      " accepted (v26 ENON)") != std::string::npos);
  assert(logText.find("material-loader: RenderChunk.material.bin size=" + std::to_string(oldChunk.size()) +
                      " rejected (unsupported format version 25") != std::string::npos);
  assert(logText.find("material-loader: Clouds.material.bin size=4 rejected (file too small") !=
         std::string::npos);

  logShutdown();
}

}  // namespace

int main() {
  testPathMatching();
  testValidation();
  testConflictDetection();
  testTryLoadAndVirtualAsset();
  std::cout << "[PASS] Material loader path matching, v26 validation, conflict detection, virtual asset & logging\n";
  return 0;
}

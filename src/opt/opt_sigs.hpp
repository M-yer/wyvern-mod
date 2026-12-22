#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

// Clean-room ARM64 signatures and verified offsets for game-side CPU optimizations
// derived directly from libminecraftpe.so (1.26.70.3 and 1.26.71.1).
// Every signature is verified to match uniquely (1 hit at exact RVA) in both builds
// by scripts/sigscan.sh (tests/sigscan.cpp).
namespace wyvern::opt {

namespace sig {

// RenderChunkGeometry::getLayerMask(const uint32_t *ranges, uint32_t, uint8_t modeA, bool modeB)
// 1.26.70.3: 0x09ed603c, 1.26.71.1: 0x09efbac8
constexpr const char *GetLayerMask =
    "7F 00 00 72 4A 00 80 52 8B 00 80 52 6A 11 8A 9A 5F 1C 00 72 ? ? ? ? ? ? ? ? "
    "EC 03 8A 9A E8 03 00 AA E0 03 1F 2A E9 03 1F AA";

// Terrain material std::map lookup(void *self, const uint64_t *layerPtr, uint8_t flag)
// 1.26.70.3: 0x0ad58ba4, 1.26.71.1: 0x0ad7e660
constexpr const char *MaterialLookup =
    "FD 7B BF A9 FD 03 00 91 08 0C 47 F8 E8 07 00 B4 29 00 40 F9 4A 1C 00 12 "
    "EB 1F 80 52 2C 00 80 52 E1 03 00 AA ED 03 08 AA 06 00 00 14 EF 01 79 92";

// Visible render-chunk pointer introsort(void **first, void **last, ptrdiff_t depth, bool leftmost)
// 1.26.70.3: 0x0adcca68, 1.26.71.1: 0x0adf2524
constexpr const char *SortVisibleChunks =
    "FF 43 02 D1 E9 23 02 6D FD 7B 03 A9 FC 6F 04 A9 FA 67 05 A9 F8 5F 06 A9 "
    "F6 57 07 A9 F4 4F 08 A9 FD C3 00 91 F9 03 03 2A F5 03 02 AA F4 03 00 AA E1 0F 00 F9";

// RenderDragon render-stage task trampoline(void *a0, void *callback, void *a2) -> callback(a2, a0)
// 1.26.70.3: 0x118478c0, 1.26.71.1: 0x1186db74
constexpr const char *RenderStageSubmit =
    "E8 03 00 AA E3 03 01 AA E0 03 02 AA E1 03 08 AA 60 00 1F D6 00 E4 00 6F "
    "? ? ? ? ? ? ? ? 08 7C 00 A9 1F 30 00 F9 00 80 00 AD 00 80 01 AD";

// Render-stage task callbacks (matched by resolved runtime address inside RenderStageSubmit)
// Particles stage A: 1.26.70.3 0x0ad938b4, 1.26.71.1 0x0adb9370
constexpr const char *StageParticleA =
    "FD 7B BE A9 F3 0B 00 F9 FD 03 00 91 F3 03 00 AA 00 00 40 F9 68 06 40 F9 "
    "01 01 1B 91 ? ? ? ? 60 22 40 A9 01 81 19 91";

// Particles stage B: 1.26.70.3 0x0ad938e8, 1.26.71.1 0x0adb93a4
constexpr const char *StageParticleB =
    "FF 43 01 D1 FD 7B 02 A9 F6 57 03 A9 F4 4F 04 A9 FD 83 00 91 55 D0 3B D5 "
    "A8 16 40 F9 A8 83 1F F8 16 4C 40 A9 C8 C2 44 F9";

// Actor shadows stage: 1.26.70.3 0x0ad939b0, 1.26.71.1 0x0adb946c
constexpr const char *StageActorShadow =
    "FF 83 04 D1 EA 53 00 FD E9 23 0B 6D FD 7B 0C A9 FC 6F 0D A9 FA 67 0E A9 "
    "F8 5F 0F A9 F6 57 10 A9 F4 4F 11 A9 FD 03 03 91 58 D0 3B D5 08 17 40 F9";

// Clouds stage: 1.26.70.3 0x0ad947f8, 1.26.71.1 0x0adba2b4
constexpr const char *StageClouds =
    "EF 3B B6 6D ED 33 01 6D EB 2B 02 6D E9 23 03 6D FD 7B 04 A9 FC 6F 05 A9 "
    "FA 67 06 A9 F8 5F 07 A9 F6 57 08 A9 F4 4F 09 A9 FD 03 01 91 FF C3 08 D1 "
    "49 D0 3B D5 28 15 40 F9 A8 03 1B F8 1B 08 40 F9 68 4B 40 F9 68 48 00 B4 "
    "15 20 40 A9 61 A3 02 91 79 63 5B 29 E9 0F 00 F9 00 19 40 F9 A8 AA 45 BD";

// Precipitation / weather stage A: 1.26.70.3 0x0ad951fc, 1.26.71.1 0x0adbacb8
constexpr const char *StageWeatherA =
    "01 A4 40 A9 08 7F 85 52 00 00 40 F9 44 01 80 52 29 9D 44 F9 22 A0 20 91 "
    "23 01 08 8B 8C B5 FF 17 08 04 40 A9 02 08 40 F9 09 01 40 F9 E0 03 08 AA";

// Precipitation / weather stage B: 1.26.70.3 0x0ad95278, 1.26.71.1 0x0adbad34
constexpr const char *StageWeatherB =
    "01 A4 40 A9 08 7F 85 52 00 00 40 F9 44 01 80 52 29 9D 44 F9 22 A0 20 91 "
    "23 01 08 8B 6D B5 FF 17 E0 03 1F 2A C0 03 5F D6 20 00 40 F9 40 00 00 B4";

// Animated texture update gate(void) -> bool (true = already updated / skip frame update)
// 1.26.70.3: 0x0ad7fe58, 1.26.71.1: 0x0ada5914
constexpr const char *AnimTexUpdateGate =
    "FF C3 01 D1 FD 7B 03 A9 F7 23 00 F9 F6 57 05 A9 F4 4F 06 A9 FD C3 00 91 "
    "55 D0 3B D5 ? ? ? ? ? ? ? ? A8 16 40 F9 E0 03 14 AA A8 83 1F F8 ? ? ? ? "
    "? ? ? ? ? ? ? ? F6 02 00 B4 C8 02 40 39 A8 02 00 34 ? ? ? ? ? ? ? ? "
    "F3 04 00 B4 61 22 00 91 20 00 80 52 37 00 80 52 ? ? ? ? ? ? ? ? "
    "C9 02 40 39 F7 23 00 39 ? ? ? ? E8 03 00 91 F4 03 00 F9 17 41 00 91 "
    "F6 4F 01 A9 E0 13 00 F9 49 04 00 35 F6 03 1F 2A";

// Actor render dispatch functor(void *ctx, void *actor)
// 1.26.70.3: 0x0ad9e2ec, 1.26.71.1: 0x0adc3da8
constexpr const char *ActorRender =
    "FF 83 02 D1 E8 2B 00 FD FD 7B 06 A9 F8 5F 07 A9 F6 57 08 A9 F4 4F 09 A9 "
    "FD 83 01 91 57 D0 3B D5 F3 03 00 AA F4 03 01 AA E8 16 40 F9 A8 83 1E F8 "
    "08 04 40 F9 15 10 40 F9";

// Block-entity render dispatch(void *levelRendererPlayer, void *blockActor, ...)
// 1.26.70.3: 0x0ad5be08, 1.26.71.1: 0x0ad818c4
constexpr const char *BlockActorRender =
    "FF 03 02 D1 FD 7B 03 A9 FA 67 04 A9 F8 5F 05 A9 F6 57 06 A9 F4 4F 07 A9 "
    "FD C3 00 91 58 D0 3B D5 08 17 40 F9 A8 83 1F F8 01 18 00 B4 28 00 40 F9 "
    "F3 03 00 AA E0 03 01 AA";

}  // namespace sig

namespace off {
constexpr size_t kMaterialMapRoot = 0x70;        // RB-tree root pointer inside material owner
constexpr size_t kCameraPos = 0x628;             // float[3] camera position in LevelRendererPlayer
constexpr size_t kActorCtxExempt = 0x10;         // pointer to {Actor *local, Actor *camera}
constexpr size_t kActorCtxCamera = 0x20;         // LevelRendererPlayer* inside ActorRender functor
constexpr size_t kActorExemptFlag = 0x228;       // uint8_t bit 0 exempts special/player actor
constexpr size_t kActorPosPtr = 0x230;           // const float[3]* (verified at Actor::getPosition 0xf563b64)
constexpr size_t kBlockActorGetPosSlot = 2;      // vtable +0x10 -> const int32_t[3]*
constexpr float kMaxWorldCoord = 30000000.0f;    // Minecraft world boundary sanity cap
}  // namespace off

// Stage suppression bit flags for RenderStageSubmit filter.
constexpr uint32_t kStageParticles = 1u << 0;
constexpr uint32_t kStageClouds    = 1u << 1;
constexpr uint32_t kStageWeather   = 1u << 2;
constexpr uint32_t kStageShadows   = 1u << 3;

// Self-calibrating 3-mode x 3-byte LUT for RenderChunkGeometry::getLayerMask.
// Calibrates directly against the game's own function (66 calls once on render thread),
// requiring zero hardcoded game tables while remaining bit-exact.
struct TerrainMaskLut {
  static constexpr uint32_t kRangeCount = 22;
  bool ready = false;
  bool failed = false;
  uint32_t lut[3][3][256]{};

  template <typename OrigFn>
  bool calibrate(OrigFn orig) {
    if (ready) return true;
    if (failed) return false;
    constexpr uint8_t kModeA[3] = {0, 1, 1};
    constexpr bool kModeB[3] = {false, false, true};
    uint32_t empty[kRangeCount * 2]{};
    for (int m = 0; m < 3; ++m) {
      if (orig(empty, 0, kModeA[m], kModeB[m]) != 0) {
        failed = true;
        return false;
      }
      uint32_t slotBit[kRangeCount]{};
      for (uint32_t s = 0; s < kRangeCount; ++s) {
        uint32_t probe[kRangeCount * 2]{};
        probe[s * 2 + 1] = 1;
        slotBit[s] = orig(probe, 0, kModeA[m], kModeB[m]);
      }
      for (int byteIdx = 0; byteIdx < 3; ++byteIdx) {
        const uint32_t base = static_cast<uint32_t>(byteIdx) * 8u;
        const uint32_t bits = (byteIdx < 2) ? 8u : (kRangeCount - 16u);
        const uint32_t limit = 1u << bits;
        for (uint32_t pat = 0; pat < limit; ++pat) {
          uint32_t acc = 0;
          for (uint32_t b = 0; b < bits; ++b) {
            if (pat & (1u << b)) acc |= slotBit[base + b];
          }
          lut[m][byteIdx][pat] = acc;
        }
      }
    }
    ready = true;
    return true;
  }

  uint32_t evaluate(const uint32_t *ranges, uint8_t modeA, bool modeB) const {
    const int m = (modeA == 0) ? 0 : (modeB ? 2 : 1);
    uint32_t b0 = 0, b1 = 0, b2 = 0;
    if (ranges[1])  b0 |= 1u << 0;
    if (ranges[3])  b0 |= 1u << 1;
    if (ranges[5])  b0 |= 1u << 2;
    if (ranges[7])  b0 |= 1u << 3;
    if (ranges[9])  b0 |= 1u << 4;
    if (ranges[11]) b0 |= 1u << 5;
    if (ranges[13]) b0 |= 1u << 6;
    if (ranges[15]) b0 |= 1u << 7;
    if (ranges[17]) b1 |= 1u << 0;
    if (ranges[19]) b1 |= 1u << 1;
    if (ranges[21]) b1 |= 1u << 2;
    if (ranges[23]) b1 |= 1u << 3;
    if (ranges[25]) b1 |= 1u << 4;
    if (ranges[27]) b1 |= 1u << 5;
    if (ranges[29]) b1 |= 1u << 6;
    if (ranges[31]) b1 |= 1u << 7;
    if (ranges[33]) b2 |= 1u << 0;
    if (ranges[35]) b2 |= 1u << 1;
    if (ranges[37]) b2 |= 1u << 2;
    if (ranges[39]) b2 |= 1u << 3;
    if (ranges[41]) b2 |= 1u << 4;
    if (ranges[43]) b2 |= 1u << 5;
    return lut[m][0][b0] | lut[m][1][b1] | lut[m][2][b2];
  }
};

// Reload-safe 2-owner flat cache for terrain material lookups (17 layers x 2 flags).
// Entries live for one game frame: after a resource reload the allocator can hand the new tree the old
// root address, so the root pointer alone cannot prove that cached node pointers are still alive.
struct MaterialLookupCache {
  static constexpr uint32_t kMaxOwners = 2;
  static constexpr uint32_t kMaxLayers = 17;

  struct Slot {
    const void *owner = nullptr;
    const void *mapRoot = nullptr;
    void *entries[kMaxLayers][2]{};
  };
  Slot slots[kMaxOwners]{};
  uint32_t frame = 0;

  void beginFrame(uint32_t current) {
    if (frame == current) return;
    *this = MaterialLookupCache{};
    frame = current;
  }

  int findOrClaim(const void *owner, const void *mapRoot) {
    for (int i = 0; i < static_cast<int>(kMaxOwners); ++i) {
      if (slots[i].owner == owner) {
        if (slots[i].mapRoot != mapRoot) {
          slots[i] = Slot{owner, mapRoot, {}};
        }
        return i;
      }
    }
    for (int i = 0; i < static_cast<int>(kMaxOwners); ++i) {
      if (slots[i].owner == nullptr) {
        slots[i] = Slot{owner, mapRoot, {}};
        return i;
      }
    }
    return -1;
  }

  void *lookup(const void *owner, const void *mapRoot, uint64_t layer, uint8_t flag, int &outSlot) {
    outSlot = -1;
    if (!owner || layer >= kMaxLayers || flag > 1) return nullptr;
    outSlot = findOrClaim(owner, mapRoot);
    if (outSlot < 0) return nullptr;
    return slots[outSlot].entries[layer][flag];
  }

  void store(int slot, uint64_t layer, uint8_t flag, void *value) {
    if (slot >= 0 && slot < static_cast<int>(kMaxOwners) && layer < kMaxLayers && flag <= 1 && value) {
      slots[slot].entries[layer][flag] = value;
    }
  }
};

// Schwartzian key-extraction sort for visible render-chunk pointer spans.
// Pre-reads each chunk's float distance key into a flat scratch buffer to avoid
// pointer-chasing cache misses during std::sort. Returns false if fallback to
// original sort is required (small span, null pointer, or NaN key).
struct ChunkSortScratch {
  struct Entry {
    float key;
    void *ptr;
  };
  std::vector<Entry> buf;

  bool sortAscending(void **first, void **last) {
    if (!first || !last || last <= first) return true;
    const size_t n = static_cast<size_t>(last - first);
    if (n < 16) return false;
    buf.resize(n);
    for (size_t i = 0; i < n; ++i) {
      void *p = first[i];
      if (!p) return false;
      const float k = *static_cast<const float *>(p);
      if (std::isnan(k)) return false;
      buf[i] = Entry{k, p};
    }
    std::sort(buf.begin(), buf.end(), [](const Entry &a, const Entry &b) { return a.key < b.key; });
    for (size_t i = 0; i < n; ++i) first[i] = buf[i].ptr;
    return true;
  }
};

// Stage callback matcher for RenderStageSubmit suppression.
struct StageFilter {
  struct Rule {
    const void *fn = nullptr;
    uint32_t flag = 0;
  };
  std::array<Rule, 6> rules{};
  uint32_t count = 0;

  void add(const void *fn, uint32_t flag) {
    if (fn && count < rules.size()) rules[count++] = Rule{fn, flag};
  }

  bool shouldSuppress(const void *fn, uint32_t activeMask) const {
    if (!activeMask || !fn) return false;
    for (uint32_t i = 0; i < count; ++i) {
      if (rules[i].fn == fn && (rules[i].flag & activeMask) != 0) return true;
    }
    return false;
  }
};

// Safe squared-distance culling predicate. Returns false (never cull) on disabled
// threshold (maxDist <= 0), NaN/Inf, or out-of-world coordinates.
inline bool shouldCullDistance(const float objPos[3], const float camPos[3], int maxDistBlocks) {
  if (maxDistBlocks <= 0) return false;
  for (int i = 0; i < 3; ++i) {
    if (!std::isfinite(objPos[i]) || !std::isfinite(camPos[i]) ||
        std::fabs(objPos[i]) > off::kMaxWorldCoord || std::fabs(camPos[i]) > off::kMaxWorldCoord) {
      return false;
    }
  }
  const float dx = objPos[0] - camPos[0];
  const float dy = objPos[1] - camPos[1];
  const float dz = objPos[2] - camPos[2];
  const float distSq = dx * dx + dy * dy + dz * dz;
  const float limit = static_cast<float>(maxDistBlocks);
  return distSq > limit * limit;
}

}  // namespace wyvern::opt

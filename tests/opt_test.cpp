#include "opt/opt_sigs.hpp"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <limits>
#include <random>
#include <vector>

using namespace wyvern::opt;

namespace {

// Reference scalar implementation mirroring libminecraftpe's 17-layer table behavior.
uint32_t refGetLayerMask(const uint32_t *ranges, uint32_t, uint8_t modeA, bool modeB) {
  // Exact 17-layer (start, count) rules across the 3 graphics modes (0..21).
  static constexpr std::pair<uint8_t, uint8_t> kRules[17][3] = {
      {{5, 1}, {4, 4}, {3, 5}},   {{13, 1}, {13, 1}, {13, 1}}, {{14, 1}, {0, 0}, {0, 0}},
      {{15, 1}, {0, 0}, {0, 0}},  {{16, 1}, {0, 0}, {0, 0}},   {{9, 1}, {9, 1}, {9, 1}},
      {{0, 1}, {0, 0}, {0, 0}},   {{7, 2}, {0, 0}, {0, 0}},    {{11, 2}, {12, 1}, {12, 1}},
      {{10, 1}, {10, 1}, {10, 1}},{{3, 2}, {3, 1}, {0, 0}},    {{2, 1}, {2, 1}, {2, 1}},
      {{1, 1}, {1, 1}, {1, 1}},   {{6, 1}, {0, 0}, {0, 0}},    {{17, 1}, {17, 2}, {17, 2}},
      {{18, 2}, {0, 0}, {0, 0}},  {{20, 2}, {21, 1}, {21, 1}},
  };
  const int m = (modeA == 0) ? 0 : (modeB ? 2 : 1);
  uint32_t mask = 0;
  for (uint32_t layer = 0; layer < 17; ++layer) {
    const auto [start, count] = kRules[layer][m];
    for (uint32_t k = 0; k < count; ++k) {
      if (ranges[(start + k) * 2 + 1] != 0) {
        mask |= (1u << layer);
        break;
      }
    }
  }
  return mask;
}

void testTerrainMaskLut() {
  TerrainMaskLut lut;
  assert(lut.calibrate(refGetLayerMask));
  assert(lut.ready && !lut.failed);

  // Zero input -> 0 in all modes
  uint32_t zeros[TerrainMaskLut::kRangeCount * 2]{};
  for (int m = 0; m < 3; ++m) {
    const uint8_t a = m == 0 ? 0 : 1;
    const bool b = m == 2;
    assert(lut.evaluate(zeros, a, b) == refGetLayerMask(zeros, 0, a, b));
  }

  // Random fuzzing: 5,000 random range arrays across all 3 modes
  std::mt19937 rng(0xC0FFEEu);
  for (int iter = 0; iter < 5000; ++iter) {
    uint32_t ranges[TerrainMaskLut::kRangeCount * 2]{};
    const uint32_t bits = rng() & ((1u << TerrainMaskLut::kRangeCount) - 1u);
    for (uint32_t s = 0; s < TerrainMaskLut::kRangeCount; ++s) {
      ranges[s * 2] = rng();
      ranges[s * 2 + 1] = (bits & (1u << s)) ? ((rng() & 0xffu) + 1u) : 0u;
    }
    for (int m = 0; m < 3; ++m) {
      const uint8_t a = m == 0 ? 0 : static_cast<uint8_t>((rng() & 0x7fu) + 1u);
      const bool b = m == 2;
      const uint32_t got = lut.evaluate(ranges, a, b);
      const uint32_t exp = refGetLayerMask(ranges, 0, a, b);
      assert(got == exp);
    }
  }

  // Calibration fails safely if reference returns non-zero for empty ranges.
  TerrainMaskLut bad;
  auto broken = [](const uint32_t *, uint32_t, uint8_t, bool) -> uint32_t { return 1u; };
  assert(!bad.calibrate(broken) && bad.failed && !bad.ready);
}

void testMaterialLookupCache() {
  MaterialLookupCache cache;
  int ownerA = 1, ownerB = 2, ownerC = 3;
  int rootA1 = 10, rootA2 = 11, rootB1 = 20;
  int mat1 = 100, mat2 = 200, mat3 = 300;
  int slot = -1;

  // Miss then hit for ownerA
  assert(cache.lookup(&ownerA, &rootA1, 5, 1, slot) == nullptr);
  assert(slot == 0);
  cache.store(slot, 5, 1, &mat1);
  assert(cache.lookup(&ownerA, &rootA1, 5, 1, slot) == &mat1);
  assert(cache.lookup(&ownerA, &rootA1, 5, 0, slot) == nullptr);

  // Root pointer change (e.g. world / resource-pack reload) auto-invalidates ownerA slot
  assert(cache.lookup(&ownerA, &rootA2, 5, 1, slot) == nullptr);
  assert(slot == 0);
  cache.store(slot, 5, 1, &mat2);
  assert(cache.lookup(&ownerA, &rootA2, 5, 1, slot) == &mat2);

  // Second owner gets slot 1; third owner safely returns slot -1 (fallback)
  assert(cache.lookup(&ownerB, &rootB1, 16, 0, slot) == nullptr && slot == 1);
  cache.store(slot, 16, 0, &mat3);
  assert(cache.lookup(&ownerB, &rootB1, 16, 0, slot) == &mat3);
  assert(cache.lookup(&ownerC, &rootB1, 0, 0, slot) == nullptr && slot == -1);

  // A reload can reuse the same root address; a new frame must still drop the old pointers.
  MaterialLookupCache reused;
  reused.beginFrame(1);
  assert(!reused.lookup(&ownerA, &rootA1, 5, 1, slot));
  reused.store(slot, 5, 1, &mat1);
  reused.beginFrame(1);
  assert(reused.lookup(&ownerA, &rootA1, 5, 1, slot) == &mat1);
  reused.beginFrame(2);
  assert(!reused.lookup(&ownerA, &rootA1, 5, 1, slot));

  // Out-of-bounds layer or flag safely returns nullptr, slot -1
  assert(cache.lookup(&ownerA, &rootA2, 17, 0, slot) == nullptr && slot == -1);
  assert(cache.lookup(&ownerA, &rootA2, 0, 2, slot) == nullptr && slot == -1);
}

void testChunkSortScratch() {
  ChunkSortScratch scratch;
  struct FakeChunk {
    float dist;
    int id;
  };
  std::mt19937 rng(12345u);
  std::uniform_real_distribution<float> dist(0.0f, 5000.0f);

  // Small arrays (< 16) return false to fall back to original sort.
  FakeChunk small[8]{};
  void *smallPtrs[8]{};
  for (int i = 0; i < 8; ++i) {
    small[i] = {float(8 - i), i};
    smallPtrs[i] = &small[i];
  }
  assert(!scratch.sortAscending(smallPtrs, smallPtrs + 8));

  // Large arrays (>= 16) sort in ascending distance order.
  constexpr size_t N = 512;
  std::vector<FakeChunk> chunks(N);
  std::vector<void *> ptrs(N);
  for (size_t i = 0; i < N; ++i) {
    chunks[i] = {dist(rng), static_cast<int>(i)};
    ptrs[i] = &chunks[i];
  }
  assert(scratch.sortAscending(ptrs.data(), ptrs.data() + N));
  for (size_t i = 1; i < N; ++i) {
    const float prev = static_cast<const FakeChunk *>(ptrs[i - 1])->dist;
    const float cur = static_cast<const FakeChunk *>(ptrs[i])->dist;
    assert(prev <= cur);
  }

  // NaN key cleanly falls back (returns false) without corrupting order.
  chunks[17].dist = std::numeric_limits<float>::quiet_NaN();
  assert(!scratch.sortAscending(ptrs.data(), ptrs.data() + N));

  // Null element cleanly falls back.
  chunks[17].dist = 1.0f;
  ptrs[3] = nullptr;
  assert(!scratch.sortAscending(ptrs.data(), ptrs.data() + N));
}

void testStageFilterAndDistanceCull() {
  StageFilter f;
  int p1 = 0, p2 = 0, c1 = 0, w1 = 0, s1 = 0, other = 0;
  f.add(&p1, kStageParticles);
  f.add(&p2, kStageParticles);
  f.add(&c1, kStageClouds);
  f.add(&w1, kStageWeather);
  f.add(&s1, kStageShadows);

  assert(!f.shouldSuppress(&p1, 0));
  assert(f.shouldSuppress(&p1, kStageParticles));
  assert(f.shouldSuppress(&p2, kStageParticles | kStageClouds));
  assert(!f.shouldSuppress(&c1, kStageParticles));
  assert(f.shouldSuppress(&c1, kStageClouds));
  assert(f.shouldSuppress(&w1, kStageWeather));
  assert(f.shouldSuppress(&s1, kStageShadows));
  assert(!f.shouldSuppress(&other, kStageParticles | kStageClouds | kStageWeather | kStageShadows));

  const float cam[3] = {100.0f, 64.0f, -200.0f};
  const float nearObj[3] = {110.0f, 64.0f, -200.0f};
  const float farObj[3] = {150.0f, 64.0f, -200.0f};
  const float nanObj[3] = {std::numeric_limits<float>::quiet_NaN(), 64.0f, -200.0f};
  const float oobObj[3] = {40000000.0f, 64.0f, -200.0f};

  assert(!shouldCullDistance(farObj, cam, 0));       // 0 = disabled
  assert(!shouldCullDistance(nearObj, cam, 32));     // 10 <= 32
  assert(shouldCullDistance(farObj, cam, 32));       // 50 > 32
  assert(!shouldCullDistance(farObj, cam, 50));      // exact boundary kept
  assert(!shouldCullDistance(nanObj, cam, 16));      // NaN never culled
  assert(!shouldCullDistance(oobObj, cam, 16));      // out-of-world never culled
}

}  // namespace

int main() {
  testTerrainMaskLut();
  testMaterialLookupCache();
  testChunkSortScratch();
  testStageFilterAndDistanceCull();
  std::puts("[PASS] opt_test: TerrainMaskLut, MaterialLookupCache, ChunkSortScratch, StageFilter, DistanceCull");
  return 0;
}

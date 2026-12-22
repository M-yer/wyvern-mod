#include "opt/game_opt.hpp"
#include "opt/game_frame.hpp"
#include "opt/opt_sigs.hpp"
#include "loader/log.hpp"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

#if defined(__ANDROID__)
#include <link.h>
#include <pl/memory/Hook.hpp>
#endif

namespace wyvern::opt {
namespace {

std::atomic<bool> gTerrainMasks{true};
std::atomic<bool> gMaterialCache{true};
std::atomic<bool> gChunkSort{true};
std::atomic<uint32_t> gStageSuppressMask{0};
std::atomic<bool> gPauseTexAnim{false};
std::atomic<int> gEntityCullDist{0};

#if defined(__ANDROID__)

struct ParsedSig {
  std::vector<uint8_t> bytes;
  std::vector<uint8_t> mask;
  size_t runStart = 0;
  size_t runLen = 0;
};

ParsedSig parseSig(const char *sigStr) {
  ParsedSig out;
  std::istringstream in(sigStr);
  for (std::string tok; in >> tok;) {
    if (tok == "?" || tok == "??") {
      out.bytes.push_back(0);
      out.mask.push_back(0);
    } else {
      out.bytes.push_back(static_cast<uint8_t>(std::stoul(tok, nullptr, 16)));
      out.mask.push_back(1);
    }
  }
  size_t run = 0;
  for (size_t i = 0; i < out.mask.size(); ++i) {
    run = out.mask[i] ? (run + 1) : 0;
    if (run > out.runLen) {
      out.runLen = run;
      out.runStart = i + 1 - run;
    }
  }
  return out;
}

struct ExecRegion {
  const uint8_t *data = nullptr;
  size_t size = 0;
  uintptr_t vaddr = 0;
};

// Scans executable segments of libminecraftpe.so for a unique match (hits == 1).
void *findUnique(const std::vector<ExecRegion> &regions, const char *sigStr, const char *name) {
  const ParsedSig sig = parseSig(sigStr);
  if (sig.bytes.empty() || sig.runLen == 0) return nullptr;
  const uint8_t *matchAddr = nullptr;
  unsigned hits = 0;
  for (const auto &reg : regions) {
    if (reg.size < sig.bytes.size()) continue;
    size_t pos = sig.runStart;
    while (pos < reg.size) {
      auto *p = static_cast<const uint8_t *>(
          memmem(reg.data + pos, reg.size - pos, sig.bytes.data() + sig.runStart, sig.runLen));
      if (!p) break;
      const size_t hitPos = static_cast<size_t>(p - reg.data);
      pos = hitPos + 1;
      const size_t start = hitPos - sig.runStart;
      if ((start & 3u) != 0 || start + sig.bytes.size() > reg.size) continue;
      size_t k = 0;
      while (k < sig.bytes.size() && (!sig.mask[k] || reg.data[start + k] == sig.bytes[k])) ++k;
      if (k == sig.bytes.size()) {
        matchAddr = reg.data + start;
        ++hits;
        if (hits > 1) break;
      }
    }
    if (hits > 1) break;
  }
  if (hits != 1) {
    logWarn("opt: signature '%s' matched %u times; disabling feature", name, hits);
    return nullptr;
  }
  return const_cast<uint8_t *>(matchAddr);
}

std::vector<ExecRegion> collectGameExecRegions(uintptr_t expectedBase) {
  struct Ctx {
    uintptr_t base;
    std::vector<ExecRegion> regions;
  } ctx{expectedBase, {}};
  dl_iterate_phdr([](dl_phdr_info *info, size_t, void *arg) {
    auto *c = static_cast<Ctx *>(arg);
    if (info->dlpi_addr != c->base) return 0;
    for (uint16_t i = 0; i < info->dlpi_phnum; ++i) {
      const auto &p = info->dlpi_phdr[i];
      if (p.p_type == PT_LOAD && (p.p_flags & (PF_R | PF_X)) == (PF_R | PF_X) && p.p_filesz > 0) {
        c->regions.push_back(ExecRegion{
            reinterpret_cast<const uint8_t *>(info->dlpi_addr + p.p_vaddr),
            static_cast<size_t>(p.p_filesz),
            static_cast<uintptr_t>(p.p_vaddr)});
      }
    }
    return 1;
  }, &ctx);
  return ctx.regions;
}

// --- Installed hook targets & trampolines ---
struct InstalledHook {
  void *target = nullptr;
  void *detour = nullptr;
};
std::vector<InstalledHook> gInstalled;

// 1. Fast terrain layer bitmask
using GetLayerMaskFn = uint32_t (*)(const uint32_t *ranges, uint32_t unused, uint8_t modeA, bool modeB);
GetLayerMaskFn gOrigGetLayerMask = nullptr;
thread_local TerrainMaskLut gMaskLut;

uint32_t hookGetLayerMask(const uint32_t *ranges, uint32_t unused, uint8_t modeA, bool modeB) {
  if (!gTerrainMasks.load(std::memory_order_relaxed) || !ranges) {
    return gOrigGetLayerMask(ranges, unused, modeA, modeB);
  }
  if (!gMaskLut.ready && !gMaskLut.calibrate(gOrigGetLayerMask)) {
    return gOrigGetLayerMask(ranges, unused, modeA, modeB);
  }
  return gMaskLut.evaluate(ranges, modeA, modeB);
}

// 2. Terrain material lookup cache
using MaterialLookupFn = void *(*)(void *self, const uint64_t *layerPtr, uint8_t flag);
MaterialLookupFn gOrigMaterialLookup = nullptr;
thread_local MaterialLookupCache gMatCache;

void *hookMaterialLookup(void *self, const uint64_t *layerPtr, uint8_t flag) {
  const uint32_t frame = gameFrame.load(std::memory_order_relaxed);
  if (!frame || !gMaterialCache.load(std::memory_order_relaxed) || !self || !layerPtr) {
    return gOrigMaterialLookup(self, layerPtr, flag);
  }
  const uint64_t layer = *layerPtr;
  const uint8_t f = flag & 0xffu;
  if (layer >= MaterialLookupCache::kMaxLayers || f > 1) {
    return gOrigMaterialLookup(self, layerPtr, flag);
  }
  const void *mapRoot = *reinterpret_cast<void *const *>(
      static_cast<const uint8_t *>(self) + off::kMaterialMapRoot);
  gMatCache.beginFrame(frame);
  int slot = -1;
  if (void *hit = gMatCache.lookup(self, mapRoot, layer, f, slot)) {
    return hit;
  }
  void *res = gOrigMaterialLookup(self, layerPtr, flag);
  gMatCache.store(slot, layer, f, res);
  return res;
}

// 3. Schwartzian visible render-chunk sort
using SortVisibleChunksFn = void (*)(void **first, void **last, ptrdiff_t depth, bool leftmost);
SortVisibleChunksFn gOrigSortVisibleChunks = nullptr;
thread_local ChunkSortScratch gSortScratch;

void hookSortVisibleChunks(void **first, void **last, ptrdiff_t depth, bool leftmost) {
  if (leftmost && gChunkSort.load(std::memory_order_relaxed) && gSortScratch.sortAscending(first, last)) {
    return;
  }
  gOrigSortVisibleChunks(first, last, depth, leftmost);
}

// 4. Render-stage task suppression (particles, clouds, weather, actor shadows)
using RenderStageSubmitFn = void (*)(void *a0, void *callback, void *a2);
RenderStageSubmitFn gOrigRenderStageSubmit = nullptr;
StageFilter gStageFilter{};

void hookRenderStageSubmit(void *a0, void *callback, void *a2) {
  const uint32_t mask = gStageSuppressMask.load(std::memory_order_relaxed);
  if (mask != 0 && gStageFilter.shouldSuppress(callback, mask)) {
    return;
  }
  gOrigRenderStageSubmit(a0, callback, a2);
}

// 5. Animated texture update pause
using AnimTexUpdateGateFn = bool (*)();
AnimTexUpdateGateFn gOrigAnimTexUpdateGate = nullptr;

bool hookAnimTexUpdateGate() {
  if (gPauseTexAnim.load(std::memory_order_relaxed)) {
    return true;
  }
  return gOrigAnimTexUpdateGate();
}

// 6. Actor distance culling
using ActorRenderFn = void (*)(void *ctx, void *actor);
ActorRenderFn gOrigActorRender = nullptr;

void hookActorRender(void *ctx, void *actor) {
  const int maxDist = gEntityCullDist.load(std::memory_order_relaxed);
  if (maxDist > 0 && ctx && actor) {
    const auto *actorBytes = static_cast<const uint8_t *>(actor);
    if ((actorBytes[off::kActorExemptFlag] & 1u) == 0) {
      const auto *ctxBytes = static_cast<const uint8_t *>(ctx);
      const void *const *exempt = *reinterpret_cast<void *const *const *>(ctxBytes + off::kActorCtxExempt);
      const bool isExempt = exempt && (exempt[0] == actor || exempt[1] == actor);
      if (!isExempt) {
        const auto *cam = *reinterpret_cast<const uint8_t *const *>(ctxBytes + off::kActorCtxCamera);
        const auto *pos = *reinterpret_cast<const float *const *>(actorBytes + off::kActorPosPtr);
        if (cam && pos) {
          const auto *camPos = reinterpret_cast<const float *>(cam + off::kCameraPos);
          if (shouldCullDistance(pos, camPos, maxDist)) {
            return;
          }
        }
      }
    }
  }
  gOrigActorRender(ctx, actor);
}

// 7. Block-entity distance culling
using BlockActorRenderFn = void (*)(void *lrp, void *blockActor, void *a2);
BlockActorRenderFn gOrigBlockActorRender = nullptr;

void hookBlockActorRender(void *lrp, void *blockActor, void *a2) {
  const int maxDist = gEntityCullDist.load(std::memory_order_relaxed);
  if (maxDist > 0 && lrp && blockActor) {
    auto *const *vtable = *reinterpret_cast<void *const *const *>(blockActor);
    if (vtable && vtable[off::kBlockActorGetPosSlot]) {
      using GetPosFn = const int32_t *(*)(void *);
      const auto getPos = reinterpret_cast<GetPosFn>(vtable[off::kBlockActorGetPosSlot]);
      const int32_t *bp = getPos(blockActor);
      if (bp) {
        const float blockPos[3] = {static_cast<float>(bp[0]) + 0.5f,
                                   static_cast<float>(bp[1]) + 0.5f,
                                   static_cast<float>(bp[2]) + 0.5f};
        const auto *camPos = reinterpret_cast<const float *>(
            static_cast<const uint8_t *>(lrp) + off::kCameraPos);
        if (shouldCullDistance(blockPos, camPos, maxDist)) {
          return;
        }
      }
    }
  }
  gOrigBlockActorRender(lrp, blockActor, a2);
}

bool attachOne(void *target, void *detour, void **origOut, const char *name) {
  if (!target) return false;
  if (pl::memory::hook(target, detour, origOut, pl::memory::HookPriority::Normal) != 0) {
    logWarn("opt: failed to hook '%s' at %p", name, target);
    return false;
  }
  gInstalled.push_back(InstalledHook{target, detour});
  return true;
}

#endif  // __ANDROID__

}  // namespace

void applyConfig(const Config &cfg) {
  gTerrainMasks.store(cfg.optTerrainMasks, std::memory_order_relaxed);
  gMaterialCache.store(cfg.optMaterialCache, std::memory_order_relaxed);
  gChunkSort.store(cfg.optChunkSort, std::memory_order_relaxed);
  uint32_t stageMask = 0;
  if (cfg.optHideParticles) stageMask |= kStageParticles;
  if (cfg.optHideClouds) stageMask |= kStageClouds;
  if (cfg.optHideWeather) stageMask |= kStageWeather;
  if (cfg.optHideShadows) stageMask |= kStageShadows;
  gStageSuppressMask.store(stageMask, std::memory_order_relaxed);
  gPauseTexAnim.store(cfg.optPauseTexAnim, std::memory_order_relaxed);
  gEntityCullDist.store(cfg.optEntityCullDist, std::memory_order_relaxed);
}

void installHooks(const Targets &targets, const Config &cfg) {
  applyConfig(cfg);
#if defined(__ANDROID__)
  if (targets.status != ResolveStatus::Ok || !targets.base) return;
  if (!gInstalled.empty()) return;

  const auto regions = collectGameExecRegions(targets.base);
  if (regions.empty()) {
    logWarn("opt: could not enumerate libminecraftpe.so executable regions; game-side opts inactive");
    return;
  }

  unsigned active = 0;
  if (void *fn = findUnique(regions, sig::GetLayerMask, "GetLayerMask")) {
    if (attachOne(fn, reinterpret_cast<void *>(&hookGetLayerMask),
                  reinterpret_cast<void **>(&gOrigGetLayerMask), "GetLayerMask")) ++active;
  }
  if (void *fn = findUnique(regions, sig::MaterialLookup, "MaterialLookup")) {
    if (attachOne(fn, reinterpret_cast<void *>(&hookMaterialLookup),
                  reinterpret_cast<void **>(&gOrigMaterialLookup), "MaterialLookup")) ++active;
  }
  if (void *fn = findUnique(regions, sig::SortVisibleChunks, "SortVisibleChunks")) {
    if (attachOne(fn, reinterpret_cast<void *>(&hookSortVisibleChunks),
                  reinterpret_cast<void **>(&gOrigSortVisibleChunks), "SortVisibleChunks")) ++active;
  }

  gStageFilter = StageFilter{};
  gStageFilter.add(findUnique(regions, sig::StageParticleA, "StageParticleA"), kStageParticles);
  gStageFilter.add(findUnique(regions, sig::StageParticleB, "StageParticleB"), kStageParticles);
  gStageFilter.add(findUnique(regions, sig::StageActorShadow, "StageActorShadow"), kStageShadows);
  gStageFilter.add(findUnique(regions, sig::StageClouds, "StageClouds"), kStageClouds);
  gStageFilter.add(findUnique(regions, sig::StageWeatherA, "StageWeatherA"), kStageWeather);
  gStageFilter.add(findUnique(regions, sig::StageWeatherB, "StageWeatherB"), kStageWeather);
  if (gStageFilter.count > 0) {
    if (void *fn = findUnique(regions, sig::RenderStageSubmit, "RenderStageSubmit")) {
      if (attachOne(fn, reinterpret_cast<void *>(&hookRenderStageSubmit),
                    reinterpret_cast<void **>(&gOrigRenderStageSubmit), "RenderStageSubmit")) ++active;
    }
  }

  if (void *fn = findUnique(regions, sig::AnimTexUpdateGate, "AnimTexUpdateGate")) {
    if (attachOne(fn, reinterpret_cast<void *>(&hookAnimTexUpdateGate),
                  reinterpret_cast<void **>(&gOrigAnimTexUpdateGate), "AnimTexUpdateGate")) ++active;
  }
  if (void *fn = findUnique(regions, sig::ActorRender, "ActorRender")) {
    if (attachOne(fn, reinterpret_cast<void *>(&hookActorRender),
                  reinterpret_cast<void **>(&gOrigActorRender), "ActorRender")) ++active;
  }
  if (void *fn = findUnique(regions, sig::BlockActorRender, "BlockActorRender")) {
    if (attachOne(fn, reinterpret_cast<void *>(&hookBlockActorRender),
                  reinterpret_cast<void **>(&gOrigBlockActorRender), "BlockActorRender")) ++active;
  }

  logInfo("opt: installed %u/7 game-side optimization hooks (stages=%u/6, masks=%d matCache=%d chunkSort=%d "
          "hideP=%d hideC=%d hideW=%d hideS=%d pauseTex=%d cullDist=%d)",
          active, gStageFilter.count, cfg.optTerrainMasks, cfg.optMaterialCache, cfg.optChunkSort,
          cfg.optHideParticles, cfg.optHideClouds, cfg.optHideWeather, cfg.optHideShadows,
          cfg.optPauseTexAnim, cfg.optEntityCullDist);
#else
  (void)targets;
#endif
}

void uninstallHooks() {
  gTerrainMasks.store(false, std::memory_order_relaxed);
  gMaterialCache.store(false, std::memory_order_relaxed);
  gChunkSort.store(false, std::memory_order_relaxed);
  gStageSuppressMask.store(0, std::memory_order_relaxed);
  gPauseTexAnim.store(false, std::memory_order_relaxed);
  gEntityCullDist.store(0, std::memory_order_relaxed);
#if defined(__ANDROID__)
  for (auto it = gInstalled.rbegin(); it != gInstalled.rend(); ++it) {
    pl::memory::unhook(it->target, it->detour);
  }
  gInstalled.clear();
  gStageFilter = StageFilter{};
#endif
}

}  // namespace wyvern::opt

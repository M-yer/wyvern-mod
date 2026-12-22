#include "adapter/frame_walker.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <utility>

namespace wyvern::adapter {
namespace {

constexpr float kIdentityMat4[16] = {
    1.0f, 0.0f, 0.0f, 0.0f,
    0.0f, 1.0f, 0.0f, 0.0f,
    0.0f, 0.0f, 1.0f, 0.0f,
    0.0f, 0.0f, 0.0f, 1.0f,
};

}  // namespace

void resolveViewClearColor(const rd::Clear &clear, float outRgba[4]) {
  if ((clear.flags & 0x8000u) != 0) {
    // Palette mode (1.26.70.3 inline 16x float4 palette at Clear + 0x008).
    const uint8_t palIdx = clear.index[0] & 0x0fu;
    for (int i = 0; i < 4; ++i) {
      outRgba[i] = clear.palette[palIdx][i];
    }
  } else {
    // Direct RGBA8 bytes in clear.index[0..3] (bgfx packs R,G,B,A in order).
    for (int i = 0; i < 4; ++i) {
      outRgba[i] = static_cast<float>(clear.index[i]) / 255.0f;
    }
  }
}

uint32_t walkUniformStream(const rd::UniformBufferHeader *ub,
                           uint32_t begin,
                           uint32_t end,
                           const std::function<void(const DecodedUniformOp &)> &visitor) {
  if (!visitor) return 0;
  return forEachUniformOp(ub, begin, end, visitor);
}

bool walkFrame(const rd::Frame &frame, WalkedFrame &out) {
  // Preserve the adapter's high-water allocations across frames.
  WalkedFrame fresh;
  fresh.views.swap(out.views);
  fresh.draws.swap(out.draws);
  fresh.bindings.swap(out.bindings);
  fresh.blits.swap(out.blits);
  fresh.sortScratch.swap(out.sortScratch);
  out = std::move(fresh);
  out.views.clear();
  out.draws.clear();
  out.bindings.clear();
  out.blits.clear();
  out.sortScratch.clear();
  if (frame.numRenderItems > rd::kMaxDrawCalls || frame.numBlitItems > rd::kMaxBlitItems) {
    return false;
  }

  out.width = frame.resolution.width;
  out.height = frame.resolution.height;
  out.resetFlags = frame.resolution.reset;
  out.totalItems = frame.numRenderItems;

  // Transient vertex/index upload spans (matching GL::submit 0x135cb758 / 0x135cb808).
  if (frame.iboffset > 0 && frame.transientIb && frame.transientIb->data &&
      frame.transientIb->handle.idx != rd::kInvalidHandle) {
    out.hasTransientIb = true;
    out.transientIbHandle = frame.transientIb->handle.idx;
    out.transientIbData = frame.transientIb->data;
    out.transientIbSize = std::min(frame.iboffset, frame.transientIb->size);
  }
  if (frame.vboffset > 0 && frame.transientVb && frame.transientVb->data &&
      frame.transientVb->handle.idx != rd::kInvalidHandle) {
    out.hasTransientVb = true;
    out.transientVbHandle = frame.transientVb->handle.idx;
    out.transientVbData = frame.transientVb->data;
    out.transientVbSize = std::min(frame.vboffset, frame.transientVb->size);
  }

  // Inverse viewRemap matching Frame::sort (0x135ad1cc..0x135ad1ec).
  std::array<uint16_t, rd::kMaxViews> viewOrder{};
  for (uint32_t i = 0; i < rd::kMaxViews; ++i) {
    const uint16_t remapped = frame.viewRemap[i];
    if (remapped < rd::kMaxViews) {
      viewOrder[remapped] = static_cast<uint16_t>(i);
    }
  }

  auto &sorted = out.sortScratch;
  sorted.reserve(frame.numRenderItems);
  bool alreadySorted = true;
  uint64_t prevKey = 0;
  for (uint32_t i = 0; i < frame.numRenderItems; ++i) {
    const uint64_t rawKey = frame.sortKeys[i];
    const uint16_t itemIdx = frame.sortValues[i];
    const uint8_t origView = rd::sort_key::decodeRawView(rawKey);
    const uint16_t order = viewOrder[origView];
    const uint64_t remappedKey =
        (rawKey & 0xc03fffffffffffffULL) | (static_cast<uint64_t>(order & 0xffu) << 54);
    if (i > 0 && remappedKey < prevKey) alreadySorted = false;
    prevKey = remappedKey;
    sorted.push_back(WalkedFrame::SortEntry{remappedKey, itemIdx, origView});
  }

  if (!alreadySorted) {
    std::stable_sort(sorted.begin(), sorted.end(),
                     [](const WalkedFrame::SortEntry &a, const WalkedFrame::SortEntry &b) {
                       return a.remappedKey < b.remappedKey;
                     });
  }

  out.draws.reserve(sorted.size());

  // Walk sorted items and partition into ordered views (including clear-only views that have draws).
  uint32_t currentViewId = UINT32_MAX;
  for (const WalkedFrame::SortEntry &entry : sorted) {
    const rd::sort_key::ItemKind kind = rd::sort_key::decodeKind(entry.remappedKey);
    if (kind == rd::sort_key::ItemKind::Skip) {
      ++out.skippedItems;
      continue;
    }
    const uint16_t viewId = entry.viewId;
    if (viewId >= rd::kMaxViews) {
      ++out.skippedItems;
      continue;
    }

    if (currentViewId != viewId) {
      currentViewId = viewId;
      const rd::View &v = frame.view[viewId];
      auto &wv = out.views.emplace_back();
      wv.viewId = viewId;
      wv.fbh = v.fbh.idx;
      wv.rect[0] = v.rect.x;
      wv.rect[1] = v.rect.y;
      wv.rect[2] = v.rect.width;
      wv.rect[3] = v.rect.height;
      wv.scissor[0] = v.scissor.x;
      wv.scissor[1] = v.scissor.y;
      wv.scissor[2] = v.scissor.width;
      wv.scissor[3] = v.scissor.height;
      wv.clearFlags = v.clear.flags;
      if (wv.clearFlags & 0x8000) {
        wv.clearMask = 0;
        for (unsigned c = 0; c < 8; ++c) {
          auto index = v.clear.index[c];
          if (index >= 16) continue;
          wv.clearMask |= 1u << c;
          std::copy_n(v.clear.palette[index], 4, wv.palette[c]);
        }
      }
      resolveViewClearColor(v.clear, wv.clearColor);
      wv.clearDepth = v.clear.depth;
      wv.clearStencil = v.clear.stencil;
      std::memcpy(wv.viewMat, v.view[0].val, sizeof(wv.viewMat));
      std::memcpy(wv.projMat, v.proj[0].val, sizeof(wv.projMat));
      wv.drawOffset = static_cast<uint32_t>(out.draws.size());
      wv.drawCount = 0;
    }

    auto &wd = out.draws.emplace_back();
    wd.itemIndex = entry.itemIdx;
    wd.program = rd::sort_key::decodeProgram(entry.remappedKey);
    wd.compute = kind == rd::sort_key::ItemKind::Compute;
    if (wd.compute) {
      const auto &cs = frame.renderItem[entry.itemIdx].compute;
      wd.groups[0] = cs.numX;
      wd.groups[1] = cs.numY;
      wd.groups[2] = cs.numZ;
      wd.indirectBuffer = cs.indirectBuffer.idx;
      wd.startIndirect = cs.startIndirect;
      wd.numIndirect = cs.numIndirect;
      wd.uniformBegin = cs.uniformBegin;
      wd.uniformEnd = cs.uniformEnd;
      wd.uniformIdx = cs.uniformIdx;
      if (cs.matrix < rd::kMaxDrawCalls && cs.numMatrices)
        std::memcpy(wd.model, frame.matrixCache.cache[cs.matrix].val, sizeof(wd.model));
      ++out.computeItems;
    } else {
      const auto &src = frame.renderItem[entry.itemIdx].draw;
      wd.indirectBuffer = src.indirectBuffer.idx;
      wd.startIndirect = src.startIndirect;
      wd.numIndirect = src.numIndirect;
      wd.instanceBuffer = src.instanceDataBuffer.idx;
      // GL checks +0x76 before consuming +0x58 (0x135cde94). A stale
      // stride alone must not activate a missing instance stream.
      wd.instanceStride = wd.instanceBuffer == rd::kInvalidHandle ? 0 : src.instanceDataStride;
      wd.instanceOffset = src.instanceDataOffset;
      wd.occlusionQuery = src.occlusionQuery.idx;
      wd.submitFlags = src.submitFlags;
      if (wd.occlusionQuery != rd::kInvalidHandle) {
        if (src.stateFlags & (1ull << 62)) ++out.occlusionQueryDraws;
        else ++out.conditionalDraws;
      }
      wd.depthBias = src.depthBias;
      wd.biasSlope = src.slopeScaledDepthBias;
      wd.biasClamp = src.depthBiasClamp;
      wd.stateFlags = src.stateFlags;
      wd.stencil = src.stencil;
      wd.rgba = src.rgba;
      // The whole-IB path passes a null byte offset (0x135cf31c).
      wd.startIndex = src.numIndices == UINT32_MAX ? 0 : src.startIndex;
      wd.numIndices = src.numIndices;
      wd.indexSize = (src.indexSize == 4u) ? 4u : 2u;
      wd.numVertices = src.numVertices;
      wd.numInstances = src.numInstances;
      wd.indexBuffer = src.indexBuffer.idx;
      wd.streamMask = src.streamMask;
      wd.uniformBegin = src.uniformBegin;
      wd.uniformEnd = src.uniformEnd;
      wd.uniformIdx = src.uniformIdx;

      for (uint32_t s = 0; s < rd::kMaxVertexStreams; ++s) {
        wd.streams[s].startVertex = src.stream[s].startVertex;
        wd.streams[s].vertexBuffer = src.stream[s].handle.idx;
        wd.streams[s].layoutHandle = src.stream[s].layoutHandle.idx;
      }

      if (src.matrix < rd::kMaxDrawCalls && src.numMatrices > 0) {
        std::memcpy(wd.model, frame.matrixCache.cache[src.matrix].val, sizeof(wd.model));
      } else {
        std::memcpy(wd.model, kIdentityMat4, sizeof(wd.model));
      }

      if (src.scissor != rd::kInvalidHandle) {
        const rd::Rect &sc = frame.rectCache.cache[src.scissor];
        wd.hasScissor = true;
        wd.scissor[0] = sc.x;
        wd.scissor[1] = sc.y;
        wd.scissor[2] = sc.width;
        wd.scissor[3] = sc.height;
      }

      ++out.drawItems;
    }
    wd.bindingOffset = static_cast<uint32_t>(out.bindings.size());
    if (frame.renderItemBind.data && entry.itemIdx < frame.renderItemBind.capacity) {
      const rd::RenderBind &rb = frame.renderItemBind.data[entry.itemIdx];
      for (uint32_t stage = 0; stage < rd::kMaxTextureSamplers; ++stage) {
        const rd::Binding &b = rb.bind[stage];
        if (b.idx == rd::kInvalidHandle && b.type != uint8_t(rd::BindingType::Sampler)) continue;
        WalkedBinding wb{};
        wb.stage = static_cast<uint8_t>(stage);
        wb.type = b.type;
        wb.handle = b.idx;
        wb.flags = b.flags;
        wb.stageBitmask = b.stageBitmask;
        wb.format = b.format;
        wb.access = b.access;
        wb.mip = b.mip;
        out.bindings.push_back(wb);
        ++wd.bindingCount;
      }
    }

    ++out.views.back().drawCount;
  }

  // GL::blit 0x135cb004: high byte is the view, low half the item index.
  // A blit-only view must run even when there is no draw to trigger it.
  std::vector<uint32_t> keys;
  for (unsigned i = 0; i < frame.numBlitItems; ++i) {
    uint32_t key = frame.blitKeys[i];
    if (uint16_t(key) >= rd::kMaxBlitItems) return false;
    keys.push_back((viewOrder[key >> 24] << 24u) | (key & 0xffffffu));
  }
  std::sort(keys.begin(), keys.end());
  size_t cursor = 0;
  for (auto key : keys) {
    const unsigned order = key >> 24;
    while (cursor < out.views.size() && viewOrder[out.views[cursor].viewId] < order)
      ++cursor;
    if (cursor == out.views.size() || viewOrder[out.views[cursor].viewId] != order) {
      WalkedView empty{};
      empty.viewId = frame.viewRemap[order];
      if (empty.viewId >= rd::kMaxViews) return false;
      empty.fbh = frame.view[empty.viewId].fbh.idx;
      out.views.insert(out.views.begin() + cursor, empty);
    }
    auto &v = out.views[cursor];
    if (!v.blitCount++) v.blitOffset = out.blits.size();
    const auto &b = frame.blitItem[uint16_t(key)];
    out.blits.push_back({b.src.idx, b.dst.idx, b.srcX, b.srcY, b.srcZ, b.dstX, b.dstY, b.dstZ, b.width,
                         b.height, b.depth, b.srcMip, b.dstMip});
  }

  return true;
}

}  // namespace wyvern::adapter

#pragma once
#include "../vk/blit.h"

#include "abi/rd_1_26_70.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <functional>
#include <vector>

namespace wyvern::adapter {

namespace rd = wyvern::abi::rd_1_26_70;

struct DecodedUniformOp {
  bool isMarker = false;
  uint16_t handle = rd::kInvalidHandle;
  rd::UniformType type = rd::UniformType::End;
  uint16_t num = 0;
  const void *data = nullptr;
  uint32_t byteSize = 0;
};

struct WalkedBinding {
  uint8_t stage = 0;
  uint8_t type = 0;
  uint16_t handle = rd::kInvalidHandle;
  uint32_t flags = 0;
  uint32_t stageBitmask = 0;
  uint8_t format = 0, access = 0, mip = 0;
};

struct WalkedStream {
  uint32_t startVertex = 0;
  uint16_t vertexBuffer = rd::kInvalidHandle;
  uint16_t layoutHandle = rd::kInvalidHandle;
};

struct WalkedDraw {
  uint16_t itemIndex = 0;
  uint16_t program = rd::kInvalidHandle;
  bool compute = false;
  uint32_t groups[3]{};
  uint16_t indirectBuffer = 0xffff, startIndirect = 0, numIndirect = 0;
  uint16_t instanceBuffer = 0xffff, instanceStride = 0;
  uint16_t occlusionQuery = rd::kInvalidHandle;
  int8_t submitFlags = 0;
  uint32_t instanceOffset = 0;
  int32_t depthBias = 0;
  float biasSlope = 0, biasClamp = 0;
  uint64_t stateFlags = 0;
  uint64_t stencil = 0;
  uint32_t rgba = 0;
  uint16_t scissor[4] = {};
  bool hasScissor = false;
  float model[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
  uint32_t startIndex = 0;
  uint32_t numIndices = 0;
  uint32_t indexSize = 2;
  uint32_t numVertices = 0;
  uint32_t numInstances = 1;
  uint16_t indexBuffer = rd::kInvalidHandle;
  uint8_t streamMask = 0;
  WalkedStream streams[rd::kMaxVertexStreams] = {};
  uint32_t uniformBegin = 0;
  uint32_t uniformEnd = 0;
  uint8_t uniformIdx = 0;
  uint32_t bindingOffset = 0;
  uint32_t bindingCount = 0;
};

struct WalkedView {
  uint16_t viewId = 0;
  uint32_t blitOffset = 0, blitCount = 0;
  uint16_t fbh = rd::kInvalidHandle;
  uint16_t rect[4] = {};
  uint16_t scissor[4]{};
  uint8_t clearMask = 0xff;
  float palette[8][4]{};
  uint16_t clearFlags = 0;
  float clearColor[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  float clearDepth = 1.0f;
  uint8_t clearStencil = 0;
  float viewMat[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
  float projMat[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
  uint32_t drawOffset = 0;
  uint32_t drawCount = 0;
};

struct WalkedFrame {
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t resetFlags = 0;
  uint32_t totalItems = 0;
  uint32_t drawItems = 0;
  uint32_t computeItems = 0;
  uint32_t skippedItems = 0;
  uint32_t occlusionQueryDraws = 0;  // draws that issue a query (state bit 62)
  uint32_t conditionalDraws = 0;     // draws gated on a query result
  bool hasTransientIb = false;
  uint16_t transientIbHandle = rd::kInvalidHandle;
  const uint8_t *transientIbData = nullptr;
  uint32_t transientIbSize = 0;
  bool hasTransientVb = false;
  uint16_t transientVbHandle = rd::kInvalidHandle;
  const uint8_t *transientVbData = nullptr;
  uint32_t transientVbSize = 0;

  struct SortEntry {
    uint64_t remappedKey;
    uint16_t itemIdx;
    uint16_t viewId;
  };

  std::vector<WyvernBlit> blits;
  std::vector<WalkedView> views;
  std::vector<WalkedDraw> draws;
  std::vector<WalkedBinding> bindings;
  std::vector<SortEntry> sortScratch;
};

// Resolves a 1.26.70.3 View::clear color into linear RGBA floats, supporting both
// direct RGBA8 mode and the 16-entry inline palette mode (clear.flags & 0x8000).
void resolveViewClearColor(const rd::Clear &clear, float outRgba[4]);

// Zero-overhead inline decoder for a RenderDragon UniformBuffer range [begin, end).
template <typename Visitor>
inline uint32_t forEachUniformOp(const rd::UniformBufferHeader *ub,
                                 uint32_t begin,
                                 uint32_t end,
                                 Visitor &&visitor) {
  if (!ub || begin >= end) return 0;
  const uint32_t limit = std::min(end, ub->size);
  if (begin >= limit) return 0;

  const auto *base = reinterpret_cast<const uint8_t *>(ub) + sizeof(rd::UniformBufferHeader);
  uint32_t pos = begin;
  uint32_t decoded = 0;

  while (pos + sizeof(uint32_t) <= limit) {
    uint32_t op = 0;
    std::memcpy(&op, base + pos, sizeof(op));
    pos += sizeof(uint32_t);

    if (op == rd::uniform_opcode::kEndOpcode) {
      break;
    }

    const rd::UniformType type = rd::uniform_opcode::type(op);
    const uint16_t num = rd::uniform_opcode::num(op);
    const uint16_t handle = rd::uniform_opcode::handle(op);
    const uint32_t byteSize = rd::uniform_opcode::byteSize(op);
    const bool isCopy = rd::uniform_opcode::isCopy(op);

    if (static_cast<uint32_t>(type) > 4u) {
      if (pos + byteSize > limit) break;
      DecodedUniformOp rec{true, handle, type, num, base + pos, byteSize};
      visitor(rec);
      ++decoded;
      pos += byteSize;
      continue;
    }

    if (byteSize == 0) {
      break;
    }

    if (isCopy) {
      if (pos + byteSize > limit) break;
      DecodedUniformOp rec{false, handle, type, num, base + pos, byteSize};
      visitor(rec);
      ++decoded;
      pos += byteSize;
    } else {
      if (pos + sizeof(const void *) > limit) break;
      const void *ptr = nullptr;
      std::memcpy(&ptr, base + pos, sizeof(ptr));
      pos += sizeof(const void *);
      if (ptr) {
        DecodedUniformOp rec{false, handle, type, num, ptr, byteSize};
        visitor(rec);
        ++decoded;
      }
    }
  }
  return decoded;
}

// Safely decodes a RenderDragon UniformBuffer range [begin, end) and invokes `visitor`
// for each valid uniform update or marker record until End opcode or range exhaustion.
uint32_t walkUniformStream(const rd::UniformBufferHeader *ub,
                           uint32_t begin,
                           uint32_t end,
                           const std::function<void(const DecodedUniformOp &)> &visitor);

// Pure Frame walker matching 1.26.70.3 Frame::sort (0x135ad184) + GL::submit (0x135cb348).
// Does not mutate `frame`. Returns false if `frame` header fails plausibility checks.
bool walkFrame(const rd::Frame &frame, WalkedFrame &out);

}  // namespace wyvern::adapter

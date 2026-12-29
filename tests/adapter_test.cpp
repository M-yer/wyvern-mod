#include "abi/rd_1_26_70.h"
#include "adapter/frame_walker.hpp"
#include "adapter/gl_recovery.hpp"
#include "adapter/resource_table.hpp"
#include "adapter/view_rect.hpp"
#include "vk/device_policy.h"
#include "vk/gpu_quirks.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace {

#define CHECK(expr)                                                            \
  do {                                                                         \
    if (!(expr)) {                                                             \
      std::fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #expr);  \
      std::exit(1);                                                            \
    }                                                                          \
  } while (0)

bool approx(float a, float b, float eps = 1e-4f) {
  return std::fabs(a - b) <= eps;
}

uint64_t makeDrawSortKey(uint8_t view, uint16_t program, uint8_t subMode, uint32_t seqOrDepth) {
  uint64_t key = 0;
  key |= (static_cast<uint64_t>(view) & 0xffULL) << 54;
  key |= (1ULL << 52);  // ItemKind::Draw (0b01)
  key |= (static_cast<uint64_t>(subMode) & 0x3ULL) << 50;
  if (subMode == 2) {
    // Sequence mode: program in bits [27:17], sequence in bits [49:28]
    key |= (static_cast<uint64_t>(seqOrDepth) & 0x3fffffULL) << 28;
    key |= (static_cast<uint64_t>(program) & 0x7ffULL) << 17;
  } else if (subMode == 1) {
    // Depth mode: program in bits [15:5], depth in bits [49:16]
    key |= (static_cast<uint64_t>(seqOrDepth) & 0xffffffffULL) << 16;
    key |= (static_cast<uint64_t>(program) & 0x7ffULL) << 5;
  } else {
    // Program/Default mode: program in bits [47:37]
    key |= (static_cast<uint64_t>(program) & 0x7ffULL) << 37;
    key |= (static_cast<uint64_t>(seqOrDepth) & 0xffffffffULL);
  }
  return key;
}

uint64_t makeComputeSortKey(uint8_t view, uint16_t program) {
  uint64_t key = 0;
  key |= (static_cast<uint64_t>(view) & 0xffULL) << 54;
  // bits [53:52] == 0b00 -> Compute
  key |= (static_cast<uint64_t>(program) & 0x7ffULL) << 21;
  return key;
}

uint64_t makeSkipSortKey(uint8_t view) {
  uint64_t key = 0;
  key |= (static_cast<uint64_t>(view) & 0xffULL) << 54;
  key |= (2ULL << 52);  // bits [53:52] == 0b10 -> Skip
  return key;
}

uint32_t encodeUniformOp(wyvern::abi::rd_1_26_70::UniformType type, uint16_t handle, uint16_t num, bool copy) {
  return (static_cast<uint32_t>(type) << 27) |
         (static_cast<uint32_t>(handle) << 11) |
         ((static_cast<uint32_t>(num) & 0x3ffu) << 1) |
         (copy ? 1u : 0u);
}

void testScaledBackbuffer() {
  uint16_t full[4] = {0, 0, 1498, 936};
  uint16_t clip[4] = {749, 468, 749, 468};
  uint16_t disabled[4] = {};
  for (auto rect : {full, clip, disabled})
    wyvern::adapter::scaleBackbufferRect(rect, 1498, 936, 1920, 1200);
  CHECK(full[2] == 1920 && full[3] == 1200);
  CHECK(clip[0] == 960 && clip[1] == 600 && clip[2] == 960 && clip[3] == 600);
  CHECK(!disabled[2] && !disabled[3]);
  std::puts("[PASS] scaled viewport and scissor edges");
}

void testFrameWalkingAndViewRemap() {
  namespace rd = wyvern::abi::rd_1_26_70;
  using namespace wyvern::adapter;

  // Allocate synthetic 1.26.70.3 Frame (~15 MiB) on heap.
  auto frame = std::make_unique<rd::Frame>();
  std::memset(frame.get(), 0, sizeof(rd::Frame));

  // Identity viewRemap except swap view 5 to execute BEFORE view 2.
  for (uint16_t i = 0; i < rd::kMaxViews; ++i) {
    frame->viewRemap[i] = i;
    frame->view[i].fbh.idx = rd::kInvalidHandle;
  }
  frame->viewRemap[0] = 5;
  frame->viewRemap[1] = 2;
  frame->viewRemap[2] = 0;
  frame->viewRemap[5] = 1;

  frame->resolution.width = 1800;
  frame->resolution.height = 810;
  frame->resolution.reset = 0x80;

  // View 5: direct RGBA8 clear (0x33, 0x66, 0x99, 0xFF).
  frame->view[5].fbh.idx = 0;  // Handle zero is an attachment target.
  frame->view[5].rect = {0, 0, 1800, 810};
  frame->view[5].clear.flags = 0x0003;  // color + depth
  frame->view[5].clear.index[0] = 51;
  frame->view[5].clear.index[1] = 102;
  frame->view[5].clear.index[2] = 153;
  frame->view[5].clear.index[3] = 255;
  frame->view[5].clear.depth = 0.75f;
  frame->view[5].view[0].val[0] = 2.0f;
  frame->view[5].proj[0].val[5] = 3.0f;

  // View 2: 1.26.70.3 inline 16-entry float4 palette clear (flags & 0x8000).
  frame->view[2].rect = {10, 20, 800, 600};
  frame->view[2].clear.flags = 0x8001;  // palette color
  frame->view[2].clear.index[0] = 7;
  frame->view[2].clear.index[1] = 0xff;
  frame->view[2].scissor = {5, 10, 20, 30};
  frame->view[2].clear.palette[7][0] = 0.25f;
  frame->view[2].clear.palette[7][1] = 0.50f;
  frame->view[2].clear.palette[7][2] = 0.75f;
  frame->view[2].clear.palette[7][3] = 1.00f;

  // MatrixCache & RectCache entries.
  frame->matrixCache.cache[4].val[12] = 42.0f;
  frame->rectCache.cache[9] = {100, 120, 300, 200};

  // GuardedBindArray with 4 items.
  std::vector<rd::RenderBind> binds(4);
  for (auto &rb : binds) {
    for (auto &b : rb.bind) b.idx = rd::kInvalidHandle;
  }
  binds[1].bind[2].idx = 77;
  binds[1].bind[2].type = static_cast<uint8_t>(rd::BindingType::Texture);
  binds[1].bind[2].flags = 0x20000000u;
  binds[1].bind[5].idx = 19;
  binds[1].bind[5].type = static_cast<uint8_t>(rd::BindingType::StorageBuffer);
  frame->renderItemBind.data = binds.data();
  frame->renderItemBind.capacity = static_cast<uint32_t>(binds.size());

  // Transient IB/VB.
  std::vector<uint8_t> tibBytes(64, 0xAB);
  std::vector<uint8_t> tvbBytes(128, 0xCD);
  rd::TransientIndexBuffer tib{tibBytes.data(), 64, 0, {11}, 0};
  rd::TransientVertexBuffer tvb{tvbBytes.data(), 128, 0, 16, {22}, {33}, 0};
  frame->transientIb = &tib;
  frame->transientVb = &tvb;
  frame->iboffset = 48;
  frame->vboffset = 96;

  // Populate 4 render items (submitted unsorted: view 2 first, then compute, skip, then view 5).
  frame->numRenderItems = 4;

  // Item 0: view 2 draw (program 41, depth mode)
  frame->sortKeys[0] = makeDrawSortKey(/*view=*/2, /*prog=*/41, /*sub=*/1, 100);
  frame->sortValues[0] = 0;
  {
    auto &d = frame->renderItem[0].draw;
    d.streamMask = 1;
    d.stream[0] = {12, {30}, {5}};
    d.indexBuffer = {rd::kInvalidHandle};
    d.numVertices = 36;
    d.numInstances = 2;
    d.scissor = rd::kInvalidHandle;
    d.indexSize = 2;
    d.stateFlags = 0x12345678ULL | (1ULL << 62);  // occlusion-query draw (BGFX_STATE_INTERNAL_OCCLUSION_QUERY)
    d.occlusionQuery.idx = 7;
  }

  // Item 1: view 5 draw (program 17, sequence mode) — MUST sort BEFORE view 2 due to viewRemap!
  frame->sortKeys[1] = makeDrawSortKey(/*view=*/5, /*prog=*/17, /*sub=*/2, 1);
  frame->sortValues[1] = 1;
  {
    auto &d = frame->renderItem[1].draw;
    d.streamMask = 1;
    d.stream[0] = {4, {22}, {33}};
    d.indexBuffer = {11};
    d.startIndex = 6;
    d.numIndices = 18;
    d.indexSize = 4;
    d.numInstances = 1;
    d.matrix = 4;
    d.numMatrices = 1;
    d.scissor = 9;
    d.uniformBegin = 8;
    d.uniformEnd = 64;
    d.uniformIdx = 0;
    d.occlusionQuery.idx = 7;  // drawn only if query 7 is visible
    d.submitFlags = 1;
  }

  // Item 2: compute item in view 5
  frame->sortKeys[2] = makeComputeSortKey(/*view=*/5, /*prog=*/99);
  frame->sortValues[2] = 2;
  frame->renderItem[2].compute.numX = 7;
  frame->renderItem[2].compute.indirectBuffer.idx = rd::kInvalidHandle;

  // Item 3: skipped item in view 2
  frame->sortKeys[3] = makeSkipSortKey(/*view=*/2);
  frame->sortValues[3] = 3;

  WalkedFrame walked{};
  CHECK(walkFrame(*frame, walked));
  CHECK(walked.width == 1800 && walked.height == 810);
  CHECK(walked.totalItems == 4);
  CHECK(walked.drawItems == 2);
  CHECK(walked.computeItems == 1);
  CHECK(walked.skippedItems == 1);
  CHECK(walked.occlusionQueryDraws == 1 && walked.conditionalDraws == 1);
  CHECK(walked.hasTransientIb && walked.transientIbHandle == 11 && walked.transientIbSize == 48);
  CHECK(walked.hasTransientVb && walked.transientVbHandle == 22 && walked.transientVbSize == 96);

  // View 5 MUST appear before View 2 because viewRemap[0] == 5, viewRemap[1] == 2.
  CHECK(walked.views.size() == 2);
  CHECK(walked.views[0].viewId == 5);
  CHECK(walked.views[0].fbh == 0 && walked.views[1].fbh == rd::kInvalidHandle);
  CHECK(walked.views[0].drawCount == 2);
  const auto &cs = walked.draws[walked.views[0].drawOffset];
  CHECK(cs.compute && cs.groups[0] == 7 && cs.program == 99 && cs.indirectBuffer == rd::kInvalidHandle);
  CHECK(approx(walked.views[0].clearColor[0], 51.0f / 255.0f));
  CHECK(approx(walked.views[0].clearColor[1], 102.0f / 255.0f));
  CHECK(approx(walked.views[0].clearColor[2], 153.0f / 255.0f));
  CHECK(approx(walked.views[0].clearDepth, 0.75f));
  CHECK(approx(walked.views[0].viewMat[0], 2.0f));
  CHECK(approx(walked.views[0].projMat[5], 3.0f));

  const auto &d0 = walked.draws[walked.views[0].drawOffset + 1];
  CHECK(d0.itemIndex == 1);
  CHECK(d0.program == 17);
  CHECK(d0.indexBuffer == 11 && d0.indexSize == 4 && d0.numIndices == 18 && d0.startIndex == 6);
  CHECK(approx(d0.model[12], 42.0f));
  CHECK(d0.hasScissor && d0.scissor[0] == 100 && d0.scissor[2] == 300);
  CHECK(d0.bindingCount == 2);
  CHECK(walked.bindings[d0.bindingOffset + 0].stage == 2 && walked.bindings[d0.bindingOffset + 0].handle == 77);
  CHECK(walked.bindings[d0.bindingOffset + 1].stage == 5 && walked.bindings[d0.bindingOffset + 1].handle == 19);

  // View 2: palette clear resolved properly.
  CHECK(walked.views[1].viewId == 2);
  CHECK(walked.views[1].scissor[3] == 30 && !(walked.views[1].clearMask & 2));
  CHECK(approx(walked.views[1].palette[0][2], 0.75f));
  CHECK(walked.views[1].drawCount == 1);
  CHECK(approx(walked.views[1].clearColor[0], 0.25f));
  CHECK(approx(walked.views[1].clearColor[1], 0.50f));
  CHECK(approx(walked.views[1].clearColor[2], 0.75f));
  const auto &d1 = walked.draws[walked.views[1].drawOffset];
  CHECK(d1.itemIndex == 0 && d1.program == 41 && d1.numVertices == 36 && d1.numInstances == 2);
  CHECK(!d1.hasScissor && d1.indexBuffer == rd::kInvalidHandle);
  CHECK(d1.occlusionQuery == 7 && d0.occlusionQuery == 7 && d0.submitFlags == 1);

  auto &whole = frame->renderItem[1].draw;
  whole.numIndices = UINT32_MAX;
  whole.instanceDataBuffer.idx = rd::kInvalidHandle;
  whole.instanceDataStride = 16;
  whole.numInstances = 0;
  CHECK(walkFrame(*frame, walked));
  CHECK(walked.draws[1].startIndex == 0 && walked.draws[1].numIndices == UINT32_MAX);
  CHECK(walked.draws[1].instanceStride == 0 && walked.draws[1].numInstances == 0);
  whole.instanceDataBuffer.idx = 0;
  whole.numInstances = 3;
  CHECK(walkFrame(*frame, walked));
  CHECK(walked.draws[1].instanceStride == 16 && walked.draws[1].numInstances == 3);

  frame->numBlitItems = 2;
  frame->blitKeys[0] = (6u << 24) | 1;
  frame->blitKeys[1] = (5u << 24);
  frame->blitItem[1].dst.idx = 22;
  CHECK(walkFrame(*frame, walked));
  CHECK(walked.views[0].blitCount == 1 && walked.views.back().viewId == 6);
  CHECK(walked.blits[1].dst == 22 && walked.views.back().drawCount == 0);
  frame->blitKeys[0] = rd::kMaxBlitItems;
  CHECK(!walkFrame(*frame, walked));
  frame->numBlitItems = 0;

  // Implausible numRenderItems rejected cleanly.
  frame->numRenderItems = rd::kMaxDrawCalls + 1;
  CHECK(!walkFrame(*frame, walked));

  std::printf("[PASS] testFrameWalkingAndViewRemap\n");
}

void testUniformStreamDecoding() {
  namespace rd = wyvern::abi::rd_1_26_70;
  using namespace wyvern::adapter;

  std::vector<uint8_t> raw(sizeof(rd::UniformBufferHeader) + 256, 0);
  auto *hdr = reinterpret_cast<rd::UniformBufferHeader *>(raw.data());
  hdr->size = 256;
  uint8_t *buf = raw.data() + sizeof(rd::UniformBufferHeader);
  uint32_t pos = 0;

  // Record 1: inline Vec4 (copy=1, handle=7, num=1, 16 bytes)
  const uint32_t op1 = encodeUniformOp(rd::UniformType::Vec4, 7, 1, true);
  std::memcpy(buf + pos, &op1, 4); pos += 4;
  const float vec[4] = {1.0f, 2.0f, 3.0f, 4.0f};
  std::memcpy(buf + pos, vec, 16); pos += 16;

  // Record 2: marker (type=5, num=5, "hello")
  const uint32_t op2 = encodeUniformOp(rd::UniformType::Count, 0, 5, true);
  std::memcpy(buf + pos, &op2, 4); pos += 4;
  std::memcpy(buf + pos, "hello", 5); pos += 5;

  // Record 3: indirect Mat4 pointer (copy=0, handle=12, num=1, 64 bytes)
  float extMat[16] = {};
  extMat[0] = 9.5f;
  const void *extPtr = extMat;
  const uint32_t op3 = encodeUniformOp(rd::UniformType::Mat4, 12, 1, false);
  std::memcpy(buf + pos, &op3, 4); pos += 4;
  std::memcpy(buf + pos, &extPtr, sizeof(extPtr)); pos += sizeof(extPtr);

  // Terminator: End opcode == 1
  const uint32_t endOp = rd::uniform_opcode::kEndOpcode;
  std::memcpy(buf + pos, &endOp, 4); pos += 4;

  // Trailing junk after End must NOT be visited.
  const uint32_t junkOp = encodeUniformOp(rd::UniformType::Vec4, 99, 1, true);
  std::memcpy(buf + pos, &junkOp, 4);

  std::vector<DecodedUniformOp> ops;
  const uint32_t count = walkUniformStream(hdr, 0, 256, [&](const DecodedUniformOp &op) {
    ops.push_back(op);
  });

  CHECK(count == 3);
  CHECK(!ops[0].isMarker && ops[0].handle == 7 && ops[0].byteSize == 16);
  float readVec[4] = {};
  std::memcpy(readVec, ops[0].data, 16);
  CHECK(approx(readVec[0], 1.0f) && approx(readVec[3], 4.0f));

  CHECK(ops[1].isMarker && ops[1].byteSize == 5);
  CHECK(std::memcmp(ops[1].data, "hello", 5) == 0);

  CHECK(!ops[2].isMarker && ops[2].handle == 12 && ops[2].byteSize == 64);
  float readMat0 = 0.0f;
  std::memcpy(&readMat0, ops[2].data, 4);
  CHECK(approx(readMat0, 9.5f));

  // Truncated range stops safely without OOB.
  CHECK(walkUniformStream(hdr, 0, 8, [&](const DecodedUniformOp &) {}) == 0);
  CHECK(walkUniformStream(nullptr, 0, 32, [&](const DecodedUniformOp &) {}) == 0);

  // Zero-std::function inline decoder matches walkUniformStream identically.
  std::vector<DecodedUniformOp> fastOps;
  const uint32_t fastCount = forEachUniformOp(hdr, 0, 256, [&](const DecodedUniformOp &op) {
    fastOps.push_back(op);
  });
  CHECK(fastCount == count && fastOps.size() == ops.size());
  for (size_t i = 0; i < ops.size(); ++i) {
    CHECK(fastOps[i].isMarker == ops[i].isMarker && fastOps[i].handle == ops[i].handle &&
          fastOps[i].byteSize == ops[i].byteSize && fastOps[i].data == ops[i].data);
  }

  std::printf("[PASS] testUniformStreamDecoding\n");
}

void testResourceTableAndRdVertexLayout() {
  namespace rd = wyvern::abi::rd_1_26_70;
  using namespace wyvern::adapter;

  ResourceTable rt;
  rt.registerIndexBuffer(1, 1024, 0, false);
  rt.registerIndexBuffer(2, 2048, 0x10, true);
  rt.registerVertexBuffer(3, 4096, 5, 0, false);
  rt.registerStorageBuffer(4, 8192, 32, 0);
  rt.registerShader(10);
  rt.registerShader(11);
  rt.registerProgram(20, 10, 11);
  rt.registerTexture(30, 0x1234);
  rt.overrideTextureInternal(30, 0xDEADu, true);
  rt.registerFrameBuffer(40, 2, false);
  rt.registerUniform(50, rd::UniformType::Mat4, 1, "u_modelViewProj");

  // Verify 19-attrib RenderDragon VertexLayout decoding (+0x06 offset[19], +0x2c attributes[19]).
  rd::VertexLayout rawLayout{};
  std::memset(&rawLayout, 0xff, sizeof(rawLayout));
  auto *bytes = reinterpret_cast<uint8_t *>(&rawLayout);
  const uint32_t hash = 0x11223344u;
  const uint16_t stride = 24;
  const uint16_t posOff = 0;
  const uint16_t posAttr = static_cast<uint16_t>((6u << 3) | 2u);  // Float, num=3
  const uint16_t colOff = 12;
  const uint16_t colAttr = static_cast<uint16_t>((0u << 3) | 3u | 0x80u);  // Uint8, num=4, normalized
  std::memcpy(bytes + 0x00, &hash, 4);
  std::memcpy(bytes + 0x04, &stride, 2);
  std::memcpy(bytes + 0x06 + 0 * 2, &posOff, 2);
  std::memcpy(bytes + 0x2c + 0 * 2, &posAttr, 2);
  std::memcpy(bytes + 0x06 + 4 * 2, &colOff, 2);
  std::memcpy(bytes + 0x2c + 4 * 2, &colAttr, 2);
  rt.registerVertexLayout(5, rawLayout);

  const auto *vl = rt.findVertexLayout(5);
  CHECK(vl && vl->hash == 0x11223344u && vl->stride == 24);
  CHECK(vl->offset[0] == 0 && vl->attributes[0] == posAttr);
  CHECK(vl->offset[4] == 12 && vl->attributes[4] == colAttr);
  CHECK(vl->attributes[18] == 0xffffu);

  const auto *tex = rt.findTexture(30);
  CHECK(tex && tex->external && tex->externalOes && tex->externalPtr == 0xDEADu);

  const auto c1 = rt.counts();
  CHECK(c1.indexBuffers == 2 && c1.vertexBuffers == 1 && c1.storageBuffers == 1);
  CHECK(c1.shaders == 2 && c1.programs == 1 && c1.textures == 1 && c1.frameBuffers == 1 && c1.uniforms == 1);

  rt.unregisterProgram(20);
  rt.unregisterStorageBuffer(4);
  rt.unregisterTexture(30);
  const auto c2 = rt.counts();
  CHECK(c2.programs == 0 && c2.storageBuffers == 0 && c2.textures == 0);

  std::printf("[PASS] testResourceTableAndRdVertexLayout\n");
}

void testCapabilityTiers() {
  using namespace wyvern::vk;

  // Owner phone: Mali-G57 MC2 Vulkan 1.1.177 (no 1.2/1.3 features) -> Tier 1.
  DeviceProbeInput mali{};
  mali.deviceName = "Mali-G57 MC2";
  mali.apiVersion = makeVkVersion(1, 1, 177);
  mali.hasGraphicsQueue = true;
  mali.hasPresentQueue = true;
  mali.hasSwapchainExt = true;
  const WyvernTierFlags maliFlags = resolveCapabilityTier(mali);
  CHECK(maliFlags.tier == WyvernTier::Tier1_Vk11);
  CHECK(maliFlags.classicRenderPass && maliFlags.pipelineCache && maliFlags.disableMsaa);
  CHECK(!maliFlags.timelineSemaphore && !maliFlags.dynamicRendering && !maliFlags.synchronization2);

  // Mid-tier Vulkan 1.2 device -> Tier 2.
  DeviceProbeInput mid{};
  mid.deviceName = "Adreno 619";
  mid.apiVersion = makeVkVersion(1, 2, 198);
  mid.hasTimelineSemaphore = true;
  mid.hasDescriptorIndexing = true;
  const WyvernTierFlags midFlags = resolveCapabilityTier(mid);
  CHECK(midFlags.tier == WyvernTier::Tier2_Vk12);
  CHECK(midFlags.timelineSemaphore && midFlags.descriptorIndexing && midFlags.imagelessFramebuffer);
  CHECK(!midFlags.dynamicRendering);

  // Tester Snapdragon Vulkan 1.3 -> Tier 3, and downgrade clamp to Tier 2 / Tier 1 works.
  DeviceProbeInput snap{};
  snap.deviceName = "Adreno 740";
  snap.apiVersion = makeVkVersion(1, 3, 250);
  snap.hasPushDescriptor = true;
  snap.hasDynamicRendering = true;
  snap.hasSynchronization2 = true;
  snap.hasExtendedDynamicState = true;
  const WyvernTierFlags t3 = resolveCapabilityTier(snap, WyvernTier::Tier3_Vk13);
  CHECK(t3.tier == WyvernTier::Tier3_Vk13);
  CHECK(t3.dynamicRendering && t3.synchronization2 && t3.pushDescriptor && t3.extendedDynamicState);

  const WyvernTierFlags t2Clamp = resolveCapabilityTier(snap, WyvernTier::Tier2_Vk12);
  CHECK(t2Clamp.tier == WyvernTier::Tier2_Vk12 && !t2Clamp.dynamicRendering);

  const WyvernTierFlags t1Clamp = resolveCapabilityTier(snap, WyvernTier::Tier1_Vk11);
  CHECK(t1Clamp.tier == WyvernTier::Tier1_Vk11 && !t1Clamp.timelineSemaphore && !t1Clamp.dynamicRendering);

  // Vulkan 1.0 rejected cleanly.
  DeviceProbeInput oldGpu{};
  oldGpu.apiVersion = makeVkVersion(1, 0, 68);
  CHECK(resolveCapabilityTier(oldGpu).tier == WyvernTier::None);

  const std::string summary = formatCapabilityTier(maliFlags);
  CHECK(summary.find("Tier1 (1.1 baseline)") != std::string::npos);
  auto extended = mali;
  extended.hasTimelineSemaphore = true;
  CHECK(formatCapabilityTier(resolveCapabilityTier(extended)).find("Tier2 (1.1 + ext)") == 0);
  CHECK(formatCapabilityTier(t3).find("Tier3 (dynamic rendering + sync2)") == 0);

  std::printf("[PASS] testCapabilityTiers\n");
}

}  // namespace

int main() {
  {
    using wyvern::adapter::VulkanGuard;
    const std::filesystem::path dir = "scripts/.build/guard-test";
    std::filesystem::remove_all(dir);
    VulkanGuard::build = "build A";
    const VulkanGuard guard(dir);
    VulkanGuard::newProcess();
    CHECK(!guard.blocked() && guard.failures() == 0);
    // Runtime failure: GL for the rest of this process, counted on disk before any restart.
    guard.fail();
    guard.fail();
    CHECK(guard.blocked() && guard.failures() == 1);
    guard.healthy();
    CHECK(guard.failures() == 1);
    // Next launch gets exactly one retry; a second failure sticks.
    VulkanGuard::newProcess();
    CHECK(!guard.blocked());
    guard.fail();
    VulkanGuard::newProcess();
    CHECK(guard.blocked() && guard.failures() == 2);
    guard.healthy();
    CHECK(guard.blocked());
    // Menu button or a new build give fresh attempts.
    guard.reset();
    CHECK(!guard.blocked());
    guard.noteFailedLaunch();
    guard.noteFailedLaunch();
    CHECK(guard.blocked());
    VulkanGuard::build = "build B";
    CHECK(!guard.blocked());
    // A healthy retry forgives the earlier failure.
    guard.noteFailedLaunch();
    guard.healthy();
    CHECK(guard.failures() == 0);
    // Without a data dir the process still stays on GL.
    const VulkanGuard memoryOnly{{}};
    memoryOnly.fail();
    CHECK(memoryOnly.blocked());
    VulkanGuard::newProcess();
    std::puts("[PASS] Vulkan retry/fallback state machine");

    wyvern::adapter::FirstFrameDeadline deadline;
    constexpr int64_t second = 1'000'000'000;
    for (int n = 1; n < deadline.kMinSubmits; ++n) CHECK(!deadline.expired(n == 1 ? 0 : 60 * second));
    CHECK(deadline.expired(60 * second));
    wyvern::adapter::FirstFrameDeadline fast;
    for (int n = 0; n < 1000; ++n) CHECK(!fast.expired(second));
    std::puts("[PASS] first frame deadline");
  }
  {
    using namespace wyvern::vk;
    const auto old = gpuQuirksFor(kVendorArm, makeVkVersion(32, 1, 0));
    CHECK(old.disableMsaa && old.avoidClearOnlyPass && old.stencilDiscardBug && !old.swapchainWidthAlign32);
    CHECK(!gpuQuirksFor(kVendorArm, makeVkVersion(41, 0, 0)).stencilDiscardBug);
    CHECK(gpuQuirksFor(kVendorImagination, 0).swapchainWidthAlign32);
    CHECK(formatGpuQuirks(gpuQuirksFor(0x5143, 0)) == "none");
    std::puts("[PASS] gpu quirks");
  }
  {
    using wyvern::adapter::FailurePolicy;
    using A = FailurePolicy::Action;
    FailurePolicy p;
    for (const char *t : {"vkQueuePresentKHR failed: VK_ERROR_SURFACE_LOST_KHR",
                          "vkAcquireNextImageKHR failed: VK_ERROR_OUT_OF_DATE_KHR", "VK_SUBOPTIMAL_KHR"})
      for (int i = 0; i < 50; ++i) CHECK(p.onFailure(t) == A::Retry);
    p.onPresent();
    CHECK(p.onFailure("vkQueueSubmit failed: VK_ERROR_OUT_OF_DEVICE_MEMORY") == A::Retry);
    CHECK(p.onFailure("vkQueueSubmit failed: VK_ERROR_OUT_OF_DEVICE_MEMORY") == A::Retry);
    CHECK(p.onFailure("vkQueueSubmit failed: VK_ERROR_OUT_OF_DEVICE_MEMORY") == A::UseGl);
    FailurePolicy q;
    CHECK(q.onFailure("anything", true) == A::UseGl);
    CHECK(FailurePolicy().onFailure("vkQueuePresentKHR failed: VK_ERROR_DEVICE_LOST") == A::UseGl);
    FailurePolicy r;  // different fatal errors do not accumulate
    CHECK(r.onFailure("a") == A::Retry && r.onFailure("b") == A::Retry && r.onFailure("a") == A::Retry);
    FailurePolicy s;  // a surface that never comes back eventually gives up
    A last = A::Retry;
    for (int i = 0; i < FailurePolicy::kMaxTransientStreak; ++i) last = s.onFailure("VK_ERROR_SURFACE_LOST_KHR");
    CHECK(last == A::UseGl);
    std::puts("[PASS] failure policy");
  }
  testScaledBackbuffer();
  testFrameWalkingAndViewRemap();
  testUniformStreamDecoding();
  testResourceTableAndRdVertexLayout();
  testCapabilityTiers();
  std::printf("ALL WYVERN ADAPTER HOST UNIT TESTS PASSED.\n");
  return 0;
}

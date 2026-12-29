// Run the game's renderer ABI against a real VK_EXT_headless_surface swapchain.
#include "host_window.h"
#include "texture_format.h"
#include "abi/rd_1_26_70.h"
#include "adapter/vk_adapter.hpp"
#include "loader/status.hpp"
#include "shader_blob.h"
#include "wyvern_vk.h"

#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

namespace wyvern::abi::rd_1_26_70 {
struct ClearQuad {};
struct TextVideoMemBlitter {};
}
namespace wyvern::boost {
int thermalStatus() { return -1; }  // Android only
}
namespace rd = wyvern::abi::rd_1_26_70;
using namespace wyvern;
using namespace wyvern::vk;

#define CHECK(x) do { if (!(x)) { \
  std::fprintf(stderr, "line %d: %s (%s)\n", __LINE__, #x, wyvern_vk_last_error()); \
  std::exit(1); } } while (0)

int main() {
  setenv("WYVERN_VK_READBACK", "1", 1);
  VkSurfaceFormatKHR formats[] = {{VK_FORMAT_UNDEFINED, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
                                  {VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR}};
  CHECK(chooseSurfaceFormat(formats, 1, false).format == VK_FORMAT_R8G8B8A8_UNORM);
  CHECK(chooseSurfaceFormat(formats, 1, true).format == VK_FORMAT_R8G8B8A8_SRGB);
  CHECK(chooseSurfaceFormat(formats, 2, true).format == VK_FORMAT_B8G8R8A8_UNORM);
  std::puts("[PASS] concrete swapchain formats for wildcard and mixed lists");

  ANativeWindow windows[3]{};
  struct Game {
    uintptr_t ndt;
    void *window;
    uint8_t caps[0x1800];
  } game{0, &windows[0], {}};
  Build build{};
  build.caps = offsetof(Game, caps);
  Targets targets{};
  targets.base = reinterpret_cast<uintptr_t>(&game);
  targets.build = &build;
  auto *ctx = static_cast<rd::RendererContextI *>(adapter::createVulkanAdapter(targets, {}, {}, nullptr));
  CHECK(ctx && windows[0].refs == 2);
  auto &v = *ctx->vptr;
  auto shader = [&](uint16_t id, ShaderStage stage, const char *source) {
    auto blob = buildBgfxShaderBlob(stage, 5, 0, {}, source);
    rd::Memory mem{blob.data(), uint32_t(blob.size()), 0};
    v.createShader(ctx, {id}, &mem);
  };
  shader(1, ShaderStage::Vertex, R"(#version 310 es
void main() {
  vec2 pos[3] = vec2[3](vec2(-1,-1),vec2(3,-1),vec2(-1,3));
  gl_Position = vec4(pos[gl_VertexID],0.,1.);
}
)");
  shader(2, ShaderStage::Fragment, R"(#version 310 es
void main() { gl_FragColor = vec4(0.,1.,float(gl_FragCoord.y < 2.),1.); }
)");
  shader(3, ShaderStage::Fragment, R"(#version 310 es
uniform sampler2D s_tex;
void main() { gl_FragColor = texture(s_tex,vec2(.375,.875)); }
)");
  v.createProgram(ctx, {1}, {1}, {2});
  v.createProgram(ctx, {2}, {1}, {3});
  for (uint16_t i = 0; i < 2; ++i) {
    uint8_t data[28] = {'T','E','X',0,67,0,0,0,4,0,4,0,1,0,1,0,1};
    rd::Memory mem{data, sizeof(data), 0};
    v.createTexture(ctx, {i}, &mem, 0x1000, 0, nullptr);
    rd::Attachment a{{i}, 0, 0};
    v.createFrameBufferAttach(ctx, {i}, 1, &a);
  }

  auto f = std::make_unique<rd::Frame>();
  rd::RenderBind bindings[3]{};
  f->renderItemBind = {bindings, 3, 0};
  f->numRenderItems = 3;
  f->resolution = {64, 64, 0};
  for (unsigned i = 0; i < rd::kMaxViews; ++i) f->viewRemap[i] = i;
  for (uint16_t i = 0; i < 3; ++i) {
    auto &view = f->view[i];
    view.fbh.idx = i == 2 ? rd::kInvalidHandle : i;
    view.rect = {0, 0, 4, 4};
    view.clear.flags = 1;
    view.clear.index[0] = view.clear.index[3] = 255;
    f->sortKeys[i] = (uint64_t(i) << 54) | (1ull << 52) | ((i ? 2ull : 1ull) << 37);
    f->sortValues[i] = i;
    auto &draw = f->renderItem[i].draw;
    draw.indexBuffer.idx = draw.indirectBuffer.idx = draw.instanceDataBuffer.idx = rd::kInvalidHandle;
    draw.scissor = rd::kInvalidHandle;
    draw.numInstances = 1;
    draw.numVertices = 3;
    draw.stateFlags = BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A | BGFX_STATE_CULL_CW;
    for (auto &b : bindings[i].bind) b.idx = rd::kInvalidHandle;
    if (i) {
      bindings[i].bind[0].idx = i - 1;
      bindings[i].bind[0].type = uint8_t(rd::BindingType::Texture);
    }
  }
  // A top-oriented scissor on a GL target writes its last row. Keep
  // gl_FragCoord and winding in GL coordinates when sampling it back.
  f->view[0].scissor = {1, 0, 2, 2};
  f->view[2].rect = {0, 0, 64, 64};
  rd::ClearQuad clear;
  rd::TextVideoMemBlitter blitter;
  auto submit = [&] { v.submit(ctx, f.get(), clear, blitter); };
  auto flip = [&](unsigned expected) {
    v.flip(ctx);
    CHECK(!v.isDeviceRemoved(ctx));
    CHECK(status::frames == expected);
  };
  std::array<uint8_t, 64> pixels{};
  renderPassAudit.reset();
  submit();
  flip(1);
  // Single backbuffer pass per frame: never ALL_COMMANDS, never compute deps (no compute shader),
  // swapchain depth/stencil discarded, offscreen full clears folded into LOAD_OP_CLEAR.
  CHECK(renderPassAudit.allCommandsDeps == 0 && renderPassAudit.computeDeps == 0 &&
        renderPassAudit.vertexDeps == 0);
  CHECK(renderPassAudit.colorLoadClear == 3 && renderPassAudit.colorLoadLoad == 0);
  CHECK(renderPassAudit.depthStoreDontCare == 1 && renderPassAudit.depthStoreStore == 0);
  v.readTexture(ctx, {0}, pixels.data(), 0);
  CHECK(pixels[0] == 255 && pixels[1] == 0 && pixels[20] == 255 && pixels[52] == 0 && pixels[53] == 255 && pixels[54] == 0);
  v.readTexture(ctx, {1}, pixels.data(), 0);
  for (int p = 0; p < 64; p += 4) CHECK(pixels[p] == 0 && pixels[p + 1] == 255);
  f->renderItem[0].draw.stateFlags = BGFX_STATE_WRITE_RGB | BGFX_STATE_CULL_CCW;
  submit();
  flip(2);
  v.readTexture(ctx, {1}, pixels.data(), 0);
  CHECK(pixels[20] == 255 && pixels[21] == 0);
  std::puts("[PASS] RenderDragon FBO 0 -> sampled FBO 1 -> Vulkan present, scissor and both cull modes");

  // Split backbuffer passes in one frame: BB pass 1 writes depth -> offscreen FBO 0 -> BB pass 2
  // tests depth without clearing (must STORE then LOAD then DONT_CARE), then full clear on BB pass 2
  // (both passes discard depth and avoid loading color/depth).
  {
    auto sf = std::make_unique<rd::Frame>();
    rd::RenderBind sbinds[3]{};
    sf->renderItemBind = {sbinds, 3, 0};
    sf->numRenderItems = 3;
    sf->resolution = {64, 64, 0};
    for (unsigned i = 0; i < rd::kMaxViews; ++i) sf->viewRemap[i] = i;
    for (uint16_t i = 0; i < 3; ++i) {
      auto &vw = sf->view[i];
      vw.fbh.idx = (i == 1) ? 0 : rd::kInvalidHandle;
      vw.rect = (i == 1) ? rd::Rect{0, 0, 4, 4} : rd::Rect{0, 0, 64, 64};
      vw.clear.flags = (i == 0) ? 3 : (i == 1 ? 1 : 0);
      vw.clear.depth = 1.0f;
      sf->sortKeys[i] = (uint64_t(i) << 54) | (1ull << 52) | (1ull << 37);
      sf->sortValues[i] = i;
      auto &d = sf->renderItem[i].draw;
      d.indexBuffer.idx = d.indirectBuffer.idx = d.instanceDataBuffer.idx = rd::kInvalidHandle;
      d.scissor = rd::kInvalidHandle;
      d.numInstances = 1;
      d.numVertices = 3;
      d.stateFlags = BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A |
                     (i == 0 ? (BGFX_STATE_WRITE_Z | BGFX_STATE_DEPTH_TEST_LESS)
                             : (i == 2 ? BGFX_STATE_DEPTH_TEST_LESS : 0ull));
      for (auto &b : sbinds[i].bind) b.idx = rd::kInvalidHandle;
    }
    renderPassAudit.reset();
    v.submit(ctx, sf.get(), clear, blitter);
    v.flip(ctx);
    CHECK(!v.isDeviceRemoved(ctx) && status::frames == 3);
    CHECK(renderPassAudit.allCommandsDeps == 0);
    CHECK(renderPassAudit.depthStoreStore == 1 && renderPassAudit.depthStoreDontCare == 1);
    CHECK(renderPassAudit.depthLoadClear == 1 && renderPassAudit.depthLoadLoad == 1);
    CHECK(renderPassAudit.colorLoadClear == 2 && renderPassAudit.colorLoadLoad == 1);

    // Now BB pass 2 full-clears color and depth -> BB pass 1 drops depth store, BB pass 2 drops load.
    sf->view[2].clear.flags = 3;
    renderPassAudit.reset();
    v.submit(ctx, sf.get(), clear, blitter);
    v.flip(ctx);
    CHECK(!v.isDeviceRemoved(ctx) && status::frames == 4);
    CHECK(renderPassAudit.allCommandsDeps == 0);
    CHECK(renderPassAudit.depthStoreStore == 0 && renderPassAudit.depthStoreDontCare == 2);
    CHECK(renderPassAudit.depthLoadClear == 2 && renderPassAudit.depthLoadLoad == 0);
    CHECK(renderPassAudit.colorLoadClear == 3 && renderPassAudit.colorLoadLoad == 0);
    status::frames = 2;  // preserve subsequent flip expectations
    std::puts("[PASS] swapchain split-pass depth liveness, clear folding and narrow subpass dependencies");
  }

  submit();
  ANativeWindow_release(&windows[0]); // Android dropped its reference.
  v.suspendContext(ctx);
  CHECK(windows[0].refs == 1);
  v.createFrameBufferWindow(ctx, {7}, &windows[2], 64, 64, 0);
  CHECK(windows[2].acquisitions == 0);
  v.destroyFrameBuffer(ctx, {7});
  flip(2);
  v.resumeContext(ctx); // PlatformData still names the pre-suspend window.
  v.preDeviceCheck(ctx);
  flip(2);
  CHECK(windows[0].acquisitions == 1);
  game.window = nullptr;
  submit();
  flip(2);
  game.window = &windows[1];
  submit();
  flip(3);
  CHECK(windows[0].refs == 0 && windows[1].refs == 2);
  submit();
  game.window = nullptr; // Loss between submit and flip without slot 9.
  flip(3);
  game.window = &windows[1];
  submit();
  flip(4);
  submit();
  game.window = &windows[2];
  flip(4);
  windows[2].available = false;
  for (unsigned i = 0; i < 5; ++i) {
    submit();
    flip(4);
  }
  CHECK(windows[2].acquisitions == 1);
  game.window = &windows[1]; // Replacement bypasses the lost-surface retry delay.
  f->resolution = {32, 32, 0};
  f->view[2].rect = {0, 0, 32, 32};
  submit();
  flip(5);
  v.suspendContext(ctx);
  v.resumeContext(ctx);
  v.createFrameBufferWindow(ctx, {7}, game.window, 32, 32, 0);
  f->view[2].fbh.idx = 7;
  submit();
  flip(6);
  v.destroyFrameBuffer(ctx, {7});
  CHECK(windows[1].acquisitions == 2 && windows[2].refs == 1);
  // The game reads "device removed" as a dead renderer and starts over, so a stale framebuffer must not say so.
  f->view[0].fbh.idx = 999;
  submit();
  CHECK(!v.isDeviceRemoved(ctx));
  flip(7);
  std::puts("[PASS] stale framebuffer skipped, frame still presented, device not reported removed");
  adapter::destroyVulkanAdapter(ctx);
  CHECK(windows[1].refs == 1);
  std::puts("[PASS] suspend, stale resume, null, replacement, resize and same-window recovery");

  // Swapchain pre-rotation: verify all four pure rotations, viewport, scissor, clears,
  // gl_Position, gl_FragCoord, dFdx/dFdy, cull/front-face, FPS overlay, readback,
  // offscreen invariance, and fallback to IDENTITY for unsupported transforms.
  {
    constexpr uint32_t kW = 64, kH = 32;
    ANativeWindow rotWin{};
    rotWin.currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    rotWin.supportedTransforms =
        VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR | VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR |
        VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR | VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR |
        VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_BIT_KHR;

    WyvernCaps caps{};
    caps.width = kW;
    caps.height = kH;
    caps.bottomLeftRenderTargets = true;
    caps.fpsOverlay = [](uint32_t surfW, uint32_t surfH, WyvernOverlayRect *outBox,
                         WyvernOverlayRect *outSegs, uint32_t maxSegs) -> uint32_t {
      CHECK(surfW == kW && surfH == kH);
      if (!outBox || !outSegs || maxSegs < 2) return 0;
      *outBox = {2, 1, 10, 5};
      outSegs[0] = {3, 2, 6, 1};
      outSegs[1] = {8, 2, 1, 3};
      return 2;
    };

    auto *vk = wyvern_vk_create(&rotWin, &caps);
    CHECK(vk != nullptr);

    auto makeShader = [&](uint16_t id, ShaderStage stage, const char *src) {
      auto blob = buildBgfxShaderBlob(stage, 5, 0, {}, src);
      rd::Memory mem{blob.data(), uint32_t(blob.size()), 0};
      vk->createShader({id}, reinterpret_cast<const bgfx::Memory *>(&mem));
      CHECK(wyvern_vk_has_shader(vk, {id}));
    };
    // Program 10: fullscreen CCW triangle passing logical screen coordinates to test
    // gl_Position, gl_FragCoord, dFdx/dFdy, and CULL_CW (keeps CCW).
    makeShader(10, ShaderStage::Vertex, R"(#version 310 es
out vec2 v_screen;
void main() {
  vec2 pos[3] = vec2[3](vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
  vec2 p = pos[gl_VertexID];
  v_screen = (p * 0.5 + 0.5) * vec2(64.0, 32.0);
  gl_Position = vec4(p, 0.0, 1.0);
}
)");
    makeShader(11, ShaderStage::Fragment, R"(#version 310 es
in vec2 v_screen;
void main() {
  vec2 dx = dFdx(v_screen);
  vec2 dy = dFdy(v_screen);
  bool derivOk = abs(dx.x - 1.0) < 0.05 && abs(dx.y) < 0.05 &&
                 abs(dy.x) < 0.05 && abs(dy.y - 1.0) < 0.05;
  gl_FragColor = vec4(gl_FragCoord.x / 64.0, gl_FragCoord.y / 32.0, derivOk ? 1.0 : 0.0, 1.0);
}
)");
    // Program 11: same CCW fullscreen triangle in magenta; must be culled by BGFX_STATE_CULL_CCW.
    makeShader(12, ShaderStage::Fragment, R"(#version 310 es
void main() { gl_FragColor = vec4(1.0, 0.0, 1.0, 1.0); }
)");
    // Program 12: asymmetric CW triangle in logical bottom-right, testing CULL_CCW + gl_FrontFacing.
    makeShader(13, ShaderStage::Vertex, R"(#version 310 es
void main() {
  // Logical GL NDC (x right, y up): CW triangle in right-bottom quadrant.
  vec2 pos[3] = vec2[3](vec2(0.15, 0.05), vec2(0.85, 0.05), vec2(0.85, -0.75));
  gl_Position = vec4(pos[gl_VertexID], 0.0, 1.0);
}
)");
    makeShader(14, ShaderStage::Fragment, R"(#version 310 es
void main() {
  gl_FragColor = vec4(gl_FrontFacing ? 1.0 : 0.0, 0.25, 0.75, 1.0);
}
)");
    // Program 13: flat mint fill for sub-viewport + view-scissor test.
    makeShader(15, ShaderStage::Fragment, R"(#version 310 es
void main() { gl_FragColor = vec4(20.0 / 255.0, 220.0 / 255.0, 140.0 / 255.0, 1.0); }
)");
    // Program 14: offscreen 8x4 bottom-left target using gl_FragCoord + dFdx/dFdy.
    makeShader(16, ShaderStage::Vertex, R"(#version 310 es
out vec2 v_off;
void main() {
  vec2 pos[3] = vec2[3](vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
  vec2 p = pos[gl_VertexID];
  v_off = (p * 0.5 + 0.5) * vec2(8.0, 4.0);
  gl_Position = vec4(p, 0.0, 1.0);
}
)");
    makeShader(17, ShaderStage::Fragment, R"(#version 310 es
in vec2 v_off;
void main() {
  vec2 dx = dFdx(v_off);
  vec2 dy = dFdy(v_off);
  bool ok = abs(dx.x - 1.0) < 0.05 && abs(dx.y) < 0.05 &&
            abs(dy.x) < 0.05 && abs(dy.y - 1.0) < 0.05;
  gl_FragColor = vec4(gl_FragCoord.x / 8.0, gl_FragCoord.y / 4.0, ok ? 1.0 : 0.0, 1.0);
}
)");
    vk->createProgram({10}, {10}, {11});
    vk->createProgram({11}, {10}, {12});
    vk->createProgram({12}, {13}, {14});
    vk->createProgram({13}, {10}, {15});
    vk->createProgram({14}, {16}, {17});

    // Offscreen 8x4 RGBA8 render target (must stay unrotated for all swapchain rotations).
    uint8_t texHdr[28] = {'T', 'E', 'X', 0, 67, 0, 0, 0, 8, 0, 4, 0, 1, 0, 1, 0, 1};
    rd::Memory texMem{texHdr, sizeof(texHdr), 0};
    vk->createTexture({0}, reinterpret_cast<const bgfx::Memory *>(&texMem), 0x1000, 0);
    bgfx::Attachment att{};
    att.handle = {0};
    vk->createFrameBuffer({0}, 1, &att);

    auto renderFrame = [&](bool halfResolution = false) {
      WyvernDrawCall offDraw{};
      offDraw.program = 14;
      offDraw.numVertices = 3;
      offDraw.stateFlags = BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A | BGFX_STATE_CULL_CW;

      WyvernDrawCall v0Draws[3]{};
      // Draw 0: CCW fullscreen triangle with draw scissor {2, 6, 24, 20}, kept by CULL_CW.
      v0Draws[0].program = 10;
      v0Draws[0].numVertices = 3;
      v0Draws[0].stateFlags = BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A | BGFX_STATE_CULL_CW;
      v0Draws[0].hasScissor = true;
      v0Draws[0].scissor[0] = 2;
      v0Draws[0].scissor[1] = 6;
      v0Draws[0].scissor[2] = 24;
      v0Draws[0].scissor[3] = 20;
      // Draw 1: CCW magenta triangle, culled by CULL_CCW.
      v0Draws[1].program = 11;
      v0Draws[1].numVertices = 3;
      v0Draws[1].stateFlags = BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A | BGFX_STATE_CULL_CCW;
      // Draw 2: CW triangle in right-bottom, kept by CULL_CCW, checks gl_FrontFacing.
      v0Draws[2].program = 12;
      v0Draws[2].numVertices = 3;
      v0Draws[2].stateFlags = BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A | BGFX_STATE_CULL_CCW;

      // View 1 draw: inside sub-viewport {34, 2, 26, 12} with view scissor {38, 4, 14, 8}.
      WyvernDrawCall v1Draw{};
      v1Draw.program = 13;
      v1Draw.numVertices = 3;
      v1Draw.stateFlags = BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A;

      WyvernViewPass views[3]{};
      views[0].viewId = 0;
      views[0].fbh = 0;
      views[0].rect[2] = 8;
      views[0].rect[3] = 4;
      views[0].scissor[0] = 1;
      views[0].scissor[1] = 0;
      views[0].scissor[2] = 6;
      views[0].scissor[3] = 3;
      views[0].clearFlags = 1;
      views[0].clearColor[0] = 0.8f;
      views[0].clearColor[1] = 0.1f;
      views[0].clearColor[2] = 0.2f;
      views[0].clearColor[3] = 1.0f;
      views[0].draws = &offDraw;
      views[0].numDraws = 1;

      views[1].viewId = 1;
      views[1].fbh = 0xffffu;
      views[1].rect[2] = kW;
      views[1].rect[3] = kH;
      views[1].projMat[11] = -1;
      views[1].projMat[15] = 0;
      views[1].clearFlags = 1;
      views[1].clearColor[0] = 20.0f / 255.0f;
      views[1].clearColor[1] = 30.0f / 255.0f;
      views[1].clearColor[2] = 50.0f / 255.0f;
      views[1].clearColor[3] = 1.0f;
      views[1].draws = v0Draws;
      views[1].numDraws = 3;

      views[2].viewId = 2;
      views[2].fbh = 0xffffu;
      views[2].rect[0] = 34;
      views[2].rect[1] = 2;
      views[2].rect[2] = 26;
      views[2].rect[3] = 12;
      views[2].scissor[0] = 38;
      views[2].scissor[1] = 4;
      views[2].scissor[2] = 14;
      views[2].scissor[3] = 8;
      views[2].clearFlags = 1;
      views[2].clearColor[0] = 240.0f / 255.0f;
      views[2].clearColor[1] = 180.0f / 255.0f;
      views[2].clearColor[2] = 40.0f / 255.0f;
      views[2].clearColor[3] = 1.0f;
      views[2].draws = &v1Draw;
      views[2].numDraws = 1;

      uint32_t executed = 0;
      CHECK(wyvern_vk_submit_views(vk, views, 3, false, nullptr, &executed,
                                   halfResolution ? kW / 2 : 0, halfResolution ? kH / 2 : 0));
      CHECK(executed == 5);
    };

    auto pxAt = [](const std::vector<uint8_t> &img, uint32_t w, uint32_t x, uint32_t y) {
      return img.data() + (y * w + x) * 4;
    };
    auto closePx = [](const uint8_t *a, const uint8_t *b, int tol = 1) {
      for (int c = 0; c < 4; ++c)
        if (std::abs(int(a[c]) - int(b[c])) > tol) return false;
      return true;
    };

    // Capture IDENTITY reference image and offscreen FBO pixels.
    renderFrame();
    std::vector<uint8_t> refLogical(kW * kH * 4, 0), refOffscreen(8 * 4 * 4, 0);
    uint32_t rw = 0, rh = 0;
    CHECK(wyvern_vk_read_swapchain(vk, refLogical.data(), uint32_t(refLogical.size()), &rw, &rh, true));
    CHECK(rw == kW && rh == kH);
    vk->readTexture({0}, refOffscreen.data(), 0);
    bool presented = false;
    CHECK(wyvern_vk_present(vk, &presented) && presented);

    // Semantic checks on the IDENTITY reference image itself.
    {
      const uint8_t bg[4] = {20, 30, 50, 255};
      const uint8_t white[4] = {255, 255, 255, 255};
      const uint8_t ovBg[4] = {5, 5, 8, 255};
      const uint8_t partialClr[4] = {240, 180, 40, 255};
      const uint8_t subDraw[4] = {20, 220, 140, 255};
      const uint8_t cwTri[4] = {255, 64, 191, 255};
      CHECK(closePx(pxAt(refLogical, kW, 63, 31), bg, 0));
      CHECK(closePx(pxAt(refLogical, kW, 1, 10), bg, 0));      // outside Draw 0 scissor
      CHECK(closePx(pxAt(refLogical, kW, 5, 2), white, 0));    // FPS overlay horizontal bar
      CHECK(closePx(pxAt(refLogical, kW, 8, 4), white, 0));    // FPS overlay vertical bar
      CHECK(closePx(pxAt(refLogical, kW, 4, 4), ovBg, 1));     // FPS overlay backing box
      CHECK(closePx(pxAt(refLogical, kW, 35, 3), partialClr, 0));  // View 1 partial clear
      CHECK(closePx(pxAt(refLogical, kW, 42, 6), subDraw, 0));     // View 1 scissored sub-viewport draw
      CHECK(closePx(pxAt(refLogical, kW, 55, 19), cwTri, 1));      // Draw 2 CW front-facing triangle
      // Draw 0: gl_FragCoord + dFdx/dFdy at logical (10, 10) -> gl_FragCoord=(10.5, 21.5).
      const uint8_t *grad = pxAt(refLogical, kW, 10, 10);
      CHECK(std::abs(int(grad[0]) - int(std::lround(10.5 / 64.0 * 255.0))) <= 2);
      CHECK(std::abs(int(grad[1]) - int(std::lround(21.5 / 32.0 * 255.0))) <= 2);
      CHECK(grad[2] == 255);  // dFdx == (1,0) and dFdy == (0,1)
      // Zero magenta pixels (Draw 1 CCW was culled by CULL_CCW).
      for (uint32_t i = 0; i < kW * kH; ++i)
        CHECK(!(refLogical[i * 4] == 255 && refLogical[i * 4 + 1] == 0 && refLogical[i * 4 + 2] == 255));
      // Offscreen FBO derivatives also exact (blue == 255 inside scissor).
      CHECK(refOffscreen[(2 * 8 + 3) * 4 + 2] == 255);
    }

    // Verify all 4 pure rotations (0, 90, 180, 270 CW).
    const VkSurfaceTransformFlagBitsKHR pureTransforms[4] = {
        VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
        VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR,
        VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR,
        VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR,
    };
    for (int t = 0; t < 4; ++t) {
      rotWin.currentTransform = pureTransforms[t];
      CHECK(wyvern_vk_recreate_swapchain(vk, &rotWin, kW, kH));
      WyvernDeviceInfo info{};
      CHECK(wyvern_vk_get_device_info(vk, &info));
      const bool swapped = (t == 1 || t == 3);
      CHECK(info.swapchainPreTransform == uint32_t(pureTransforms[t]));
      CHECK(info.swapchainWidth == kW && info.swapchainHeight == kH);
      CHECK(info.swapchainPhysicalWidth == (swapped ? kH : kW));
      CHECK(info.swapchainPhysicalHeight == (swapped ? kW : kH));

      renderFrame();

      // 1. Raw physical swapchain readback must have swapped extent and exact rotated pixels.
      std::vector<uint8_t> phys(kW * kH * 4, 0);
      uint32_t pw = 0, ph = 0;
      CHECK(wyvern_vk_read_swapchain(vk, phys.data(), uint32_t(phys.size()), &pw, &ph, false));
      CHECK(pw == (swapped ? kH : kW) && ph == (swapped ? kW : kH));
      for (uint32_t y = 0; y < kH; ++y) {
        for (uint32_t x = 0; x < kW; ++x) {
          uint32_t xp = x, yp = y;
          if (t == 1) { xp = kH - 1 - y; yp = x; }
          else if (t == 2) { xp = kW - 1 - x; yp = kH - 1 - y; }
          else if (t == 3) { xp = y; yp = kW - 1 - x; }
          CHECK(closePx(pxAt(phys, pw, xp, yp), pxAt(refLogical, kW, x, y), 1));
        }
      }
      if (t != 0) CHECK(phys != refLogical);

      // 2. Un-rotated logical readback must match IDENTITY pixel-for-pixel.
      std::vector<uint8_t> logical(kW * kH * 4, 0);
      uint32_t lw = 0, lh = 0;
      CHECK(wyvern_vk_read_swapchain(vk, logical.data(), uint32_t(logical.size()), &lw, &lh, true));
      CHECK(lw == kW && lh == kH);
      for (uint32_t y = 0; y < kH; ++y)
        for (uint32_t x = 0; x < kW; ++x)
          CHECK(closePx(pxAt(logical, kW, x, y), pxAt(refLogical, kW, x, y), 1));

      // 3. Offscreen target rendered in the same frame must remain unrotated.
      std::vector<uint8_t> off(8 * 4 * 4, 0);
      vk->readTexture({0}, off.data(), 0);
      CHECK(off == refOffscreen);

      CHECK(wyvern_vk_present(vk, &presented) && presented);
    }

    // At half resolution gl_FragCoord is in a 32x16 target and the per-pixel
    // varying advances by two. The HUD subviewport/scissor remains pixel-exact.
    for (auto transform : pureTransforms) {
      rotWin.currentTransform = transform;
      CHECK(wyvern_vk_recreate_swapchain(vk, &rotWin, kW, kH));
      renderPassAudit.reset();
      renderFrame(true);
      // Nothing resumes the scene, so its depth/stencil is not stored.
      CHECK(renderPassAudit.depthStoreStore == 0 && renderPassAudit.depthStoreDontCare == 2);
      CHECK(renderPassAudit.stencilStoreStore == 0);
      std::vector<uint8_t> scaled(kW * kH * 4);
      CHECK(wyvern_vk_read_swapchain(vk, scaled.data(), scaled.size(), &rw, &rh, true));
      const auto *world = pxAt(scaled, kW, 10, 10);
      CHECK(std::abs(int(world[0]) - 21) <= 2 && std::abs(int(world[1]) - 86) <= 2 && world[2] == 0);
      for (unsigned y = 2; y < 14; ++y)
        for (unsigned x = 34; x < 60; ++x)
          CHECK(closePx(pxAt(scaled, kW, x, y), pxAt(refLogical, kW, x, y), 0));
      CHECK(wyvern_vk_present(vk, &presented) && presented);
      renderFrame();
      CHECK(wyvern_vk_read_swapchain(vk, scaled.data(), scaled.size(), &rw, &rh, true));
      CHECK(scaled == refLogical);
      CHECK(wyvern_vk_present(vk, &presented) && presented);
    }
    std::puts("[PASS] scaled world fragments, native HUD and live return to 100% across all rotations");

    // Rotated swapchain pass planning: analyzeFramePasses must compare view rects against
    // logicalExtent (64x32), not rotated physical swapchainExtent (32x64), so views with
    // rect.x >= physicalWidth stay in sync and full logical clears fold into LOAD_OP_CLEAR.
    {
      rotWin.currentTransform = VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR;
      CHECK(wyvern_vk_recreate_swapchain(vk, &rotWin, kW, kH));
      WyvernDrawCall bbDraw0{};
      bbDraw0.program = 13;
      bbDraw0.numVertices = 3;
      bbDraw0.stateFlags =
          BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A | BGFX_STATE_WRITE_Z | BGFX_STATE_DEPTH_TEST_LESS;
      WyvernDrawCall offDraw{};
      offDraw.program = 14;
      offDraw.numVertices = 3;
      offDraw.stateFlags = BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A;
      WyvernDrawCall bbDraw2{};
      bbDraw2.program = 13;
      bbDraw2.numVertices = 3;
      bbDraw2.stateFlags = BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A | BGFX_STATE_DEPTH_TEST_LESS;

      WyvernViewPass splitViews[3]{};
      splitViews[0].viewId = 0;
      splitViews[0].fbh = 0xffffu;
      splitViews[0].rect[0] = 34;
      splitViews[0].rect[1] = 0;
      splitViews[0].rect[2] = 30;
      splitViews[0].rect[3] = 32;
      splitViews[0].clearFlags = 3;
      splitViews[0].clearDepth = 1.0f;
      splitViews[0].draws = &bbDraw0;
      splitViews[0].numDraws = 1;

      splitViews[1].viewId = 1;
      splitViews[1].fbh = 0;
      splitViews[1].rect[2] = 8;
      splitViews[1].rect[3] = 4;
      splitViews[1].clearFlags = 1;
      splitViews[1].draws = &offDraw;
      splitViews[1].numDraws = 1;

      splitViews[2].viewId = 2;
      splitViews[2].fbh = 0xffffu;
      splitViews[2].rect[2] = kW;
      splitViews[2].rect[3] = kH;
      splitViews[2].clearFlags = 0;
      splitViews[2].clearDepth = 1.0f;
      splitViews[2].draws = &bbDraw2;
      splitViews[2].numDraws = 1;

      uint32_t executed = 0;
      renderPassAudit.reset();
      CHECK(wyvern_vk_submit_views(vk, splitViews, 3, false, nullptr, &executed) && executed == 3);
      CHECK(wyvern_vk_present(vk, &presented) && presented);
      CHECK(renderPassAudit.begun == 3);
      CHECK(renderPassAudit.depthStoreStore == 1 && renderPassAudit.depthStoreDontCare == 1);
      CHECK(renderPassAudit.depthLoadClear == 1 && renderPassAudit.depthLoadLoad == 1);
      CHECK(renderPassAudit.colorLoadClear == 2 && renderPassAudit.colorLoadLoad == 1);

      splitViews[2].clearFlags = 3;
      renderPassAudit.reset();
      CHECK(wyvern_vk_submit_views(vk, splitViews, 3, false, nullptr, &executed) && executed == 3);
      CHECK(wyvern_vk_present(vk, &presented) && presented);
      CHECK(renderPassAudit.begun == 3);
      CHECK(renderPassAudit.depthStoreStore == 0 && renderPassAudit.depthStoreDontCare == 2);
      CHECK(renderPassAudit.depthLoadClear == 2 && renderPassAudit.depthLoadLoad == 0);
      CHECK(renderPassAudit.colorLoadClear == 3 && renderPassAudit.colorLoadLoad == 0);

      // Scaled, with an offscreen view in the middle of the scene: it is resumed, so depth is kept.
      splitViews[0].projMat[11] = splitViews[2].projMat[11] = -1;
      splitViews[0].projMat[15] = splitViews[2].projMat[15] = 0;
      splitViews[2].clearFlags = 0;
      renderPassAudit.reset();
      CHECK(wyvern_vk_submit_views(vk, splitViews, 3, false, nullptr, &executed, kW / 2, kH / 2) && executed == 3);
      CHECK(wyvern_vk_present(vk, &presented) && presented);
      CHECK(renderPassAudit.depthStoreStore == 2 && renderPassAudit.depthStoreDontCare == 1);
      CHECK(renderPassAudit.depthLoadLoad == 1);
    }

    // Fallback to IDENTITY when currentTransform is not a pure rotation (mirror) or unsupported.
    struct FallbackCase {
      uint32_t current;
      uint32_t supported;
    } fallbacks[2] = {
        {VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_BIT_KHR, rotWin.supportedTransforms},
        {VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR, VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR},
    };
    for (const auto &fc : fallbacks) {
      rotWin.currentTransform = fc.current;
      rotWin.supportedTransforms = fc.supported;
      CHECK(wyvern_vk_recreate_swapchain(vk, &rotWin, kW, kH));
      WyvernDeviceInfo info{};
      CHECK(wyvern_vk_get_device_info(vk, &info));
      CHECK(info.swapchainPreTransform == VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR);
      CHECK(info.swapchainWidth == kW && info.swapchainHeight == kH);
      CHECK(info.swapchainPhysicalWidth == kW && info.swapchainPhysicalHeight == kH);
      renderFrame();
      std::vector<uint8_t> phys(kW * kH * 4, 0);
      uint32_t pw = 0, ph = 0;
      CHECK(wyvern_vk_read_swapchain(vk, phys.data(), uint32_t(phys.size()), &pw, &ph, false));
      CHECK(pw == kW && ph == kH);
      for (uint32_t y = 0; y < kH; ++y)
        for (uint32_t x = 0; x < kW; ++x)
          CHECK(closePx(pxAt(phys, pw, x, y), pxAt(refLogical, kW, x, y), 1));
      CHECK(wyvern_vk_present(vk, &presented) && presented);
    }

    wyvern_vk_destroy(vk);
    CHECK(rotWin.refs == 1);
    std::puts("[PASS] swapchain pre-rotation (0/90/180/270, viewport, scissor, clear, gl_Position, gl_FragCoord, dFdx/dFdy, cull, overlay, readback, offscreen & identity fallback)");
  }
}

#include "../memory_pool.h"
#include "wyvern_vk.h"
#include "host_window.h"
#include "texture_format.h"
#include "shader_blob.h"
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#define CHECK(x)                                                                                               \
  do {                                                                                                         \
    if (!(x)) {                                                                                                \
      std::fprintf(stderr, "%d: %s (%s)\n", __LINE__, #x, wyvern_vk_last_error());                             \
      std::exit(1);                                                                                            \
    }                                                                                                          \
  } while (0)

static bgfx::RendererContextI *ctx;

static void texture(uint16_t id, uint32_t format = 67, uint16_t size = 4, uint8_t levels = 1,
                    uint16_t layers = 1, bool cube = false, const bgfx::Memory *pixels = nullptr,
                    uint32_t flags = 0x1000, uint8_t skip = 0) {
  uint8_t data[28] = {'T', 'E', 'X'};
  std::memcpy(data + 4, &format, 4);
  std::memcpy(data + 8, &size, 2);
  std::memcpy(data + 10, &size, 2);
  std::memcpy(data + 14, &layers, 2);
  data[16] = levels;
  data[17] = cube;
  std::memcpy(data + 20, &pixels, 8);
  bgfx::Memory mem{data, sizeof(data)};
  ctx->createTexture({id}, &mem, flags, skip);
  CHECK(ctx->getInternal({id}));
}

static void submit(WyvernViewPass *views, unsigned count = 1) {
  CHECK(wyvern_vk_submit_views(ctx, views, count, false, nullptr));
}

static void offscreen() {
  texture(1, 67, 4, 1, 1, false, nullptr, 0x3000);
  texture(2);
  bgfx::Attachment a{};
  a.handle = {1};
  bgfx::Attachment slots[2] = {{}, a};
  slots[0].handle = BGFX_INVALID_HANDLE;
  ctx->createFrameBuffer({7}, 2, slots);
  WyvernViewPass views[3]{};
  views[0].fbh = 7;
  views[0].clearFlags = 1;
  views[0].clearColor[0] = 1;
  views[1] = views[0];
  views[1].rect[0] = 2;
  views[1].clearColor[0] = 0;
  WyvernBlit copy{1, 2, 0, 0, 0, 0, 0, 0, 4, 4, 1, 0, 0};
  views[2].blits = &copy;
  views[2].numBlits = 1;
  submit(views, 3);
  uint8_t pixels[64]{};
  ctx->readTexture({2}, pixels, 0);
  CHECK(pixels[0] == 255 && pixels[8] == 0 && pixels[60] == 0 && pixels[63] == 255);
  ctx->resizeTexture({1}, 2, 2, 1, 1);
  submit(views);
  ctx->readTexture({1}, pixels, 0);
  CHECK(pixels[12] == 255);
  ctx->destroyTexture({1});
  ctx->destroyFrameBuffer({7});
  ctx->destroyTexture({2});
  std::puts("[PASS] offscreen, partial clear, copy, readback, resize and teardown");
}

static unsigned decoded = 0;
static void textures() {
  using namespace wyvern::vk;
  CHECK(formats[67].linear == VK_FORMAT_R8G8B8A8_UNORM && formats[87].linear == VK_FORMAT_D24_UNORM_S8_UINT);
  CHECK(formats[8].size(5, 7) == 32 && formats[9].size(5, 7) == 64 && formats[33].size(1, 1) == 16);
  CHECK(astcFootprint(27) == 9 && astcFootprint(28) == 7 && astcFootprint(29) == 8);
  WyvernDeviceInfo info{};
  CHECK(wyvern_vk_get_device_info(ctx, &info));
  unsigned expected = 0;
  for (unsigned id = 0; id < 34; ++id) {
    if (info.textureCaps[id] & BGFX_CAPS_FORMAT_TEXTURE_2D_EMULATED) ++expected;
    uint8_t data[64]{};
    bgfx::Memory mem{data, unsigned(formats[id].size(4, 4))};
    texture(3, id, 4, 1, 1, false, &mem, 0);
  }
  CHECK(decoded == expected);
  if (info.textureCaps[33] & BGFX_CAPS_FORMAT_TEXTURE_2D_EMULATED) {
    texture(6);
    WyvernBlit b{3, 6, 0, 0, 0, 0, 0, 0, 4, 4, 1, 0, 0};
    WyvernViewPass v{};
    v.blits = &b;
    v.numBlits = 1;
    submit(&v);
    uint8_t rgba[64]{};
    ctx->readTexture({6}, rgba, 0);
    CHECK(rgba[0] == 255 && rgba[63] == 255);
  }
  uint8_t chain[84]{};
  chain[64] = 42;
  chain[80] = 99;
  bgfx::Memory initial{chain, sizeof(chain)};
  texture(3, 67, 4, 3, 1, false, &initial, 0, 1);
  uint8_t out[64]{};
  ctx->readTexture({3}, out, 0);
  CHECK(out[0] == 42);
  ctx->readTexture({3}, out, 1);
  CHECK(out[0] == 99);
  for (bool cube : {false, true}) {
    texture(4, 67, 4, 2, cube ? 1 : 2, cube);
    uint8_t update[16] = {55, 0, 0, 255, 0, 0, 0, 0, 66, 0, 0, 255};
    bgfx::Memory mem{update, sizeof(update)};
    ctx->updateTexture({4}, cube ? 5 : 0, 1, {1, 0, 1, 2}, cube ? 0 : 1, 1, 8, &mem);
    WyvernBlit b{4, 3, 0, 0, uint16_t(cube ? 5 : 1), 0, 0, 0, 2, 2, 1, 1, 0};
    WyvernViewPass v{};
    v.blits = &b;
    v.numBlits = 1;
    submit(&v);
    ctx->readTexture({3}, out, 0);
    CHECK(out[4] == 55 && out[12] == 66);
  }
  // Atlas with a full mip chain but only mip 0 uploaded: minified levels must carry mip 0's colour.
  texture(7, 67, 4, 3);
  uint8_t solid[64];
  for (unsigned i = 0; i < 16; ++i) std::memcpy(solid + i * 4, "\x0a\x14\x1e\xff", 4);
  bgfx::Memory solidMem{solid, sizeof(solid)};
  ctx->updateTexture({7}, 0, 0, {0, 0, 4, 4}, 0, 1, 16, &solidMem);
  for (unsigned m = 1; m < 3; ++m) {
    ctx->readTexture({7}, out, m);
    CHECK(out[0] == 10 && out[1] == 20 && out[2] == 30 && out[3] == 255);
  }
  // A resized texture forgets which mips the old image had, so they are filled again.
  ctx->updateTexture({7}, 0, 1, {0, 0, 2, 2}, 0, 1, 8, &solidMem);
  ctx->resizeTexture({7}, 4, 4, 3, 1);
  ctx->updateTexture({7}, 0, 0, {0, 0, 4, 4}, 0, 1, 16, &solidMem);
  ctx->readTexture({7}, out, 1);
  CHECK(out[0] == 10 && out[3] == 255);
  // Cubemap: each face lands on its own layer (+X,-X,+Y,-Y,+Z,-Z).
  texture(8, 67, 4, 1, 1, true);
  for (unsigned side = 0; side < 6; ++side) {
    for (unsigned i = 0; i < 16; ++i) std::memcpy(solid + i * 4, (uint8_t[]){uint8_t(side * 10 + 1), 0, 0, 255}, 4);
    ctx->updateTexture({8}, side, 0, {0, 0, 4, 4}, 0, 1, 16, &solidMem);
  }
  for (unsigned side = 0; side < 6; ++side) {
    WyvernBlit b{8, 3, 0, 0, uint16_t(side), 0, 0, 0, 4, 4, 1, 0, 0};
    WyvernViewPass v{};
    v.blits = &b;
    v.numBlits = 1;
    submit(&v);
    ctx->readTexture({3}, out, 0);
    CHECK(out[0] == side * 10 + 1);
  }
  texture(5, 67, 4, 3);
  bgfx::Attachment a{};
  a.handle = {5};
  a.resolve = BGFX_RESOLVE_AUTO_GEN_MIPS;
  ctx->createFrameBuffer({5}, 1, &a);
  WyvernViewPass v{};
  v.fbh = 5;
  v.clearFlags = 1;
  v.clearColor[2] = 1;
  submit(&v);
  ctx->readTexture({5}, out, 2);
  CHECK(out[2] == 255);
  std::printf("[PASS] 34 compressed formats (%u decoder calls), skip, pitch, cube, array, mip resolve\n",
              decoded);
}

using namespace wyvern::vk;

static void shader(uint16_t id, ShaderStage stage, const char *source,
                   std::vector<BgfxUniformDecl> uniforms = {}) {
  auto blob = buildBgfxShaderBlob(stage, stage == ShaderStage::Compute ? 3 : 5, 0, uniforms, source);
  bgfx::Memory mem{blob.data(), unsigned(blob.size())};
  ctx->createShader({id}, &mem);
  CHECK(wyvern_vk_has_shader(ctx, {id}));
}

static void compute() {
  shader(10, ShaderStage::Compute, R"(#version 310 es
layout(local_size_x=1,local_size_y=1) in;
layout(std430,binding=0) readonly buffer Input { vec4 color; };
layout(rgba8,binding=1) writeonly uniform highp image2D target;
uniform vec4 padding[3];
uniform vec4 u_scale;
void main() { imageStore(target,ivec2(gl_GlobalInvocationID.xy),color*u_scale + padding[0]); }
)",
         {{"unused", bgfx::UniformType::Mat4, 1}, {"u_scale", bgfx::UniformType::Vec4, 1},
          {"padding", bgfx::UniformType::Vec4, 1}});
  ctx->createProgram({10}, {10}, BGFX_INVALID_HANDLE);
  CHECK(wyvern_vk_has_program(ctx, {10}));
  texture(10, 67, 4, 2, 1, false, nullptr, 0x1000 | 0x100000);
  ctx->createUniform({10}, bgfx::UniformType::Vec4, 1, "u_scale");
  float color[] = {1, 0, 1, 1};
  wyvern_vk_create_storage_buffer(ctx, 10, 16, 16, 0);
  wyvern_vk_update_storage_buffer(ctx, 10, 0, color, 16);
  WyvernDrawBinding bindings[] = {{0, 4, 10}, {1, 0, 10, 0, 0, 67, 1, 1}};
  WyvernDrawCall draw{};
  draw.compute = true;
  draw.program = 10;
  draw.bindings = bindings;
  draw.numBindings = 2;
  draw.groups[0] = draw.groups[1] = 2;
  draw.groups[2] = 1;
  draw.applyUniforms = [](bgfx::RendererContextI *vk, const WyvernDrawCall &d) {
    float scale[] = {d.indirectBuffer == 0xffff ? 1.f : 0.f, 1, 1, 1};
    vk->updateUniform(10, scale, 16);
  };
  WyvernViewPass v{};
  v.draws = &draw;
  v.numDraws = 1;
  submit(&v);
  uint8_t pixels[16]{};
  ctx->readTexture({10}, pixels, 1);
  CHECK(pixels[12] == 255 && pixels[13] == 0 && pixels[14] == 255);
  uint32_t args[8] = {2, 2, 1};
  bgfx::Memory mem{reinterpret_cast<uint8_t *>(args), sizeof(args)};
  ctx->createVertexBuffer({10}, &mem, BGFX_INVALID_HANDLE, 0);
  draw.indirectBuffer = 10;
  draw.numIndirect = 1;
  submit(&v);
  ctx->readTexture({10}, pixels, 1);
  CHECK(pixels[12] == 0 && pixels[14] == 255);
  draw.indirectBuffer = 0xffff;
  for (unsigned i = 0; i < 5; ++i) {
    color[1] = float(i % 2);
    wyvern_vk_update_storage_buffer(ctx, 10, 0, color, sizeof(color));
    submit(&v);
  }
  float green = 1;
  wyvern_vk_update_storage_buffer(ctx, 10, sizeof(float), &green, sizeof(green));
  submit(&v);
  wyvern_vk_destroy_storage_buffer(ctx, 10);
  ctx->readTexture({10}, pixels, 1);
  CHECK(pixels[12] == 255 && pixels[13] == 255 && pixels[14] == 255);
  std::puts("[PASS] consecutive full SSBO updates, partial overwrite and deferred destruction");
  ctx->destroyProgram({10});
  ctx->destroyVertexBuffer({10});
  std::puts("[PASS] direct and indirect dispatch, UBO + SSBO binding 0, storage mip and readback");
}

// RenderDragon GL type tables at 0x1410db58 (70.3) and 0x14134d18 (71.1):
// slots 3 and 4 are GL_UNSIGNED_SHORT (0x1403) and GL_SHORT (0x1402).
static void transformedAtlas() {
  shader(40, ShaderStage::Vertex, R"(#version 310 es
in vec2 a_position;
in vec2 a_texcoord0;
uniform mat4 u_modelViewProj;
out vec2 uv;
void main() {
  uv = a_texcoord0;
  gl_Position = u_modelViewProj * vec4(a_position,0.,1.);
}
)", {{"u_modelViewProj", bgfx::UniformType::Mat4, 1, 0, 4}});
  shader(41, ShaderStage::Fragment, R"(#version 310 es
uniform highp sampler2D s_atlas;
in vec2 uv;
void main() { gl_FragColor = texture(s_atlas,uv); }
)", {{"s_atlas", bgfx::UniformType::Sampler, 1, 0, 1}});
  ctx->createProgram({40}, {40}, {41});
  CHECK(wyvern_vk_has_program(ctx, {40}));
  uint8_t atlas[16] = {255,0,0,255, 0,255,0,255, 0,0,255,255, 255,255,0,255};
  bgfx::Memory texels{atlas, sizeof(atlas)};
  texture(40, 67, 2, 1, 1, false, &texels, BGFX_SAMPLER_POINT);
  texture(41, 67, 8);
  bgfx::Attachment a{};
  a.handle = {41};
  ctx->createFrameBuffer({40}, 1, &a);
  uint16_t indices[] = {0, 1, 2, 2, 1, 3};
  bgfx::Memory ib{reinterpret_cast<uint8_t *>(indices), sizeof(indices)};
  ctx->createIndexBuffer({40}, &ib, 0);
  WyvernDrawBinding binding{0, 3, 40, BGFX_SAMPLER_POINT};
  WyvernDrawCall draw{};
  draw.program = 40;
  draw.streamMask = 1;
  draw.indexBuffer = 40;
  draw.numIndices = 6;
  draw.numVertices = 4;
  draw.bindings = &binding;
  draw.numBindings = 1;
  draw.stateFlags = BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A;
  // Rotate 90 degrees and translate one pixel right and one up.
  draw.model[0] = draw.model[5] = 0;
  draw.model[1] = 1;
  draw.model[4] = -1;
  draw.model[12] = draw.model[13] = .25f;
  WyvernViewPass pass{};
  pass.fbh = 40;
  pass.draws = &draw;
  pass.numDraws = 1;
  pass.clearFlags = 1;
  std::fill_n(pass.clearColor, 4, 0.f);

  struct Vertex { float x, y; uint16_t u, v; };
  for (uint16_t type : {3, 4}) {
    const uint16_t end = type == 3 ? UINT16_MAX : INT16_MAX;
    Vertex quad[] = {{-.5f,.5f,0,0}, {-.5f,-.5f,0,end}, {.5f,.5f,end,0}, {.5f,-.5f,end,end}};
    WyvernRdVertexLayout layout{};
    layout.hash = 400 + type;
    layout.stride = sizeof(Vertex);
    std::fill_n(layout.attributes, 19, 0xffff);
    layout.attributes[0] = (6 << 3) | 1;
    layout.attributes[10] = (type << 3) | 0x181; // normalized pair, 0x199 on title draws
    layout.offset[10] = offsetof(Vertex, u);
    const uint16_t id = 40 + type;
    wyvern_vk_register_rd_vertex_layout(ctx, id, layout);
    bgfx::Memory vb{reinterpret_cast<uint8_t *>(quad), sizeof(quad)};
    ctx->createVertexBuffer({id}, &vb, {id}, 0);
    draw.streams[0].vertexBuffer = id;
    unsigned executed = 0;
    CHECK(wyvern_vk_submit_views(ctx, &pass, 1, false, nullptr, &executed) && executed == 1);
    uint8_t pixels[8 * 8 * 4]{};
    ctx->readTexture({41}, pixels, 0);
    // Top row samples the atlas's right column. Check the clear border too.
    const uint8_t clear[4]{};
    for (int y = 0; y < 8; ++y)
      for (int x = 0; x < 8; ++x) {
        bool inside = x >= 3 && x < 7 && y >= 1 && y < 5;
        auto expected = inside ? atlas + 4 * (2 * ((x - 3) / 2) + (4 - y) / 2) : clear;
        CHECK(!std::memcmp(pixels + 4 * (8 * y + x), expected, 4));
      }
  }
  std::puts("[PASS] rotated and translated indexed atlas with unsigned and signed normalized UVs");
}

// glVertexAttribPointer with normalized=false converts the integer value to float.
// Exercise a scalar joint index and an accessed component of a signed vector.
static void scaledInputs() {
  shader(44, ShaderStage::Vertex, R"(#version 310 es
in vec2 a_position;
in float a_indices;
in uvec4 a_texcoord4;
in vec2 a_texcoord0;
out vec4 v_color;
void main() {
  v_color = vec4(float(a_indices == 5.), float(a_texcoord0.y == -2.), float(a_texcoord4.b == 234u), 1.);
  gl_Position = vec4(a_position,0.,1.);
}
)");
  shader(45, ShaderStage::Fragment, R"(#version 310 es
in vec4 v_color;
void main() { gl_FragColor = v_color; }
)");
  ctx->createProgram({44}, {44}, {45});
  struct Vertex { float x, y; uint16_t joint, pad; int16_t u, v; uint8_t data[4] = {0, 0, 234, 0}; };
  Vertex tri[] = {{-1,-1,5,0,0,-2}, {3,-1,5,0,0,-2}, {-1,3,5,0,0,-2}};
  WyvernRdVertexLayout layout{};
  layout.hash = 445;
  layout.stride = sizeof(Vertex);
  std::fill_n(layout.attributes, 19, 0xffff);
  layout.attributes[0] = (6 << 3) | 1;
  layout.attributes[8] = 0x118; // tablet character, one unsigned short
  layout.attributes[10] = (4 << 3) | 1;
  layout.attributes[14] = 3; // Play UI consumes four bytes directly as uvec4
  layout.offset[14] = offsetof(Vertex, data);
  layout.offset[8] = offsetof(Vertex, joint);
  layout.offset[10] = offsetof(Vertex, u);
  wyvern_vk_register_rd_vertex_layout(ctx, 45, layout);
  bgfx::Memory vb{reinterpret_cast<uint8_t *>(tri), sizeof(tri)};
  ctx->createVertexBuffer({45}, &vb, {45}, 0);
  texture(45);
  bgfx::Attachment a{};
  a.handle = {45};
  ctx->createFrameBuffer({45}, 1, &a);
  WyvernDrawCall draw{};
  draw.program = 44;
  draw.streamMask = 1;
  draw.streams[0].vertexBuffer = 45;
  draw.numVertices = 3;
  draw.stateFlags = BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A;
  WyvernViewPass pass{};
  pass.fbh = 45;
  pass.draws = &draw;
  pass.numDraws = 1;
  disableScaledVertexFormats = true;
  unsigned executed = 0;
  CHECK(wyvern_vk_submit_views(ctx, &pass, 1, false, nullptr, &executed) && executed == 1);
  disableScaledVertexFormats = false;
  uint8_t pixels[64]{};
  ctx->readTexture({45}, pixels, 0);
  for (unsigned i = 0; i < 64; i += 4) CHECK(pixels[i] == 255 && pixels[i + 1] == 255 && pixels[i + 2] == 255);
  std::puts("[PASS] numeric bone indices, signed components and native uint inputs without scaled formats");
}

static void graphics() {
  shader(20, ShaderStage::Vertex, R"(#version 310 es
in vec2 a_position;
in vec4 a_color0;
in vec4 i_data0;
out vec4 unused;
out vec4 tint;
void main() {
  gl_Position = vec4(a_position, -0.5, 1.0);
  unused = vec4(0.);
  tint = a_color0 * i_data0;
}
)");
  shader(21, ShaderStage::Fragment, R"(#version 310 es
in vec4 tint;
uniform sampler2D s_tex;
void main() {
  gl_FragData[0] = textureLod(s_tex,vec2(0.5),0.) * tint;
  gl_FragData[1] = vec4(float(gl_FragCoord.y > 2.),1.,0.,1.);
}
)");
  ctx->createProgram({20}, {20}, {21});
  CHECK(wyvern_vk_has_program(ctx, {20}));
  float pos[] = {-1, -1, 3, -1, -1, 3};
  float colors[] = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1};
  uint32_t args[8] = {3, 1};
  auto vb = [](uint16_t id, void *data, unsigned bytes) {
    bgfx::Memory mem{static_cast<uint8_t *>(data), bytes};
    ctx->createVertexBuffer({id}, &mem, {id}, 0);
  };
  vb(20, pos, sizeof(pos));
  vb(21, colors, sizeof(colors));
  vb(22, args, sizeof(args));
  for (unsigned i = 0; i < 2; ++i) {
    WyvernRdVertexLayout layout{};
    layout.hash = i + 10;
    layout.stride = i ? 16 : 8;
    std::fill_n(layout.attributes, 19, 0xffff);
    layout.attributes[i ? 4 : 0] = (6 << 3) | (i ? 3 : 1);
    wyvern_vk_register_rd_vertex_layout(ctx, 20 + i, layout);
  }
  texture(20);
  texture(21);
  texture(22, 87);
  texture(23, 67, 4, 1, 1, false, nullptr, 0x201000);
  bgfx::Attachment a[3]{};
  for (unsigned i = 0; i < 3; ++i)
    a[i].handle.idx = 20 + i;
  ctx->createFrameBuffer({20}, 3, a);
  a[0].handle = {23};
  ctx->createFrameBuffer({21}, 1, a);
  WyvernViewPass v[2]{};
  v[0].fbh = 21;
  v[0].clearFlags = 1;
  v[0].clearColor[0] = 0.5f;
  v[0].clearColor[1] = v[0].clearColor[2] = 0;
  v[1].fbh = 20;
  v[1].clearFlags = 0x8007;
  v[1].palette[0][2] = 1;
  v[1].palette[1][0] = 1;
  v[1].clearStencil = 3;
  v[1].scissor[0] = 1;
  v[1].scissor[2] = 3;
  v[1].scissor[3] = 4;
  ctx->createUniform({20}, bgfx::UniformType::Sampler, 1, "s_tex");
  uint32_t unit = 3;
  ctx->updateUniform(20, &unit, sizeof(unit));
  WyvernDrawBinding binding{3, 3, 23};
  WyvernDrawCall draw{};
  draw.bindings = &binding;
  draw.numBindings = 1;
  draw.program = 20;
  draw.streamMask = 3;
  draw.streams[0].vertexBuffer = 20;
  draw.streams[1].vertexBuffer = 21;
  draw.instanceBuffer = 21;
  draw.instanceStride = 16;
  draw.indirectBuffer = 22;
  draw.numIndirect = 1;
  draw.stateFlags = BGFX_STATE_WRITE_MASK | BGFX_STATE_DEPTH_TEST_LESS;
  draw.stencil = BGFX_STENCIL_TEST_EQUAL | BGFX_STENCIL_FUNC_RMASK(255) | BGFX_STENCIL_FUNC_REF(3);
  draw.hasScissor = true;
  draw.scissor[1] = 1;
  draw.scissor[2] = 3;
  draw.scissor[3] = 2;
  v[1].draws = &draw;
  v[1].numDraws = 1;
  unsigned executed = 0;
  CHECK(wyvern_vk_submit_views(ctx, v, 2, false, nullptr, &executed) && executed == 1);
  uint8_t first[64]{}, second[64]{};
  ctx->readTexture({20}, first, 0);
  ctx->readTexture({21}, second, 0);
  for (unsigned i = 0; i < 16; ++i) {
    bool covered = (i % 4 == 1 || i % 4 == 2) && (i / 4 == 1 || i / 4 == 2);
    if (covered) CHECK(second[4 * i] == (i / 4 == 1 ? 255 : 0));
    CHECK(covered ? (first[4 * i] >= 126 && first[4 * i] <= 129 && second[4 * i + 1] == 255)
                  : (first[4 * i + 2] == 255 && second[4 * i] == 255));
  }
  v[1].clearStencil = 4;
  draw.indirectBuffer = 0xffff;
  draw.numVertices = 3;
  submit(v, 2);
  ctx->readTexture({20}, first, 0);
  CHECK(first[22] == 255);
  std::puts("[PASS] sRGB pass sampling, MRT, stencil reject, depth, scissor, streams, instance and indirect");
  // RenderDragon layouts can lack attributes the material declares (here a_color0 and i_data0).
  // GL reads a constant; the backend binds a zero default instead of failing pipeline creation.
  v[1].clearStencil = 3;
  draw.streamMask = 1;
  draw.instanceStride = 0;
  executed = 0;
  CHECK(wyvern_vk_submit_views(ctx, v, 2, false, nullptr, &executed) && executed == 1);
  CHECK(!ctx->isDeviceRemoved());
  ctx->readTexture({20}, first, 0);
  CHECK(first[20] == 0 && first[21] == 0 && first[23] == 0 && first[2] == 255);
  ctx->createDynamicVertexBuffer({30}, 64, 0);
  ctx->createDynamicIndexBuffer({30}, 32, 0);
  draw.streams[0].vertexBuffer = 30;
  draw.streams[0].layoutHandle = 20;
  draw.indexBuffer = 30;
  draw.numIndices = 3;
  draw.indexSize = 2;
  uint16_t indices[] = {0, 1, 2};
  float outside[] = {4, 4, 5, 4, 4, 5};
  for (unsigned i = 0; i < 6; ++i) {
    CHECK(wyvern_vk_upload_transient(ctx, false, 30, i % 2 ? pos : outside, sizeof(pos)));
    CHECK(wyvern_vk_upload_transient(ctx, true, 30, indices, sizeof(indices)));
    CHECK(wyvern_vk_submit_views(ctx, v, 2, false, nullptr, &executed) && executed == 1);
  }
  ctx->destroyDynamicVertexBuffer({30});
  ctx->destroyDynamicIndexBuffer({30});
  ctx->createDynamicVertexBuffer({30}, 64, 0);
  CHECK(wyvern_vk_upload_transient(ctx, false, 30, outside, sizeof(outside)));
  ctx->readTexture({20}, first, 0);
  CHECK(first[22] == 0 && first[2] == 255);
  std::puts("[PASS] transient VB/IB reuse, handle replacement and pixel readback");
  wyvern_vk_take_draw_stats(ctx);
  draw.numInstances = 0;
  CHECK(wyvern_vk_submit_views(ctx, v, 2, false, nullptr, &executed) && !executed);
  draw.numInstances = 1;
  draw.scissor[0] = 8;
  CHECK(wyvern_vk_submit_views(ctx, v, 2, false, nullptr, &executed) && !executed);
  auto stats = wyvern_vk_take_draw_stats(ctx);
  CHECK(stats.empty == 1 && stats.clipped == 1 && !stats.rejected);
  CHECK(!wyvern_vk_take_draw_stats(ctx).empty);
  std::puts("[PASS] zero instances and empty scissor counted separately");
  std::puts("[PASS] missing vertex and instance attributes read zero instead of failing the pipeline");
}

static void batchingAndAsyncUploads() {
  wyvern_vk_take_draw_stats(ctx);
  // Create a 4x4 RGBA texture with initial green pixels, draw it, update to blue, draw again,
  // and destroy an in-flight texture — all with zero synchronous GPU waits.
  uint8_t green[64]{};
  uint8_t blue[64]{};
  for (unsigned i = 0; i < 64; i += 4) {
    green[i + 1] = 255; green[i + 3] = 255;
    blue[i + 2] = 255;  blue[i + 3] = 255;
  }
  bgfx::Memory inner{green, sizeof(green)};
  uint8_t hdr[28] = {'T','E','X',0, 67,0,0,0, 4,0, 4,0, 1,0, 1,0, 1};
  const bgfx::Memory *innerPtr = &inner;
  std::memcpy(hdr + 20, &innerPtr, sizeof(innerPtr));
  bgfx::Memory texMem{hdr, sizeof(hdr)};
  ctx->createTexture({60}, &texMem, 0, 0);
  texture(61);
  bgfx::Attachment att{};
  att.handle = {61};
  ctx->createFrameBuffer({61}, 1, &att);

  shader(60, ShaderStage::Vertex, R"(#version 310 es
void main() {
  vec2 pos[3] = vec2[3](vec2(-1,-1),vec2(3,-1),vec2(-1,3));
  gl_Position = vec4(pos[gl_VertexID],0.,1.);
}
)");
  shader(61, ShaderStage::Fragment, R"(#version 310 es
uniform sampler2D s_tex;
void main() { gl_FragColor = texture(s_tex, vec2(0.5)); }
)");
  ctx->createProgram({60}, {60}, {61});

  WyvernDrawBinding bind{};
  bind.stage = 0;
  bind.type = 3;
  bind.handle = 60;
  WyvernDrawCall draw{};
  draw.program = 60;
  draw.numVertices = 3;
  draw.numInstances = 1;
  draw.stateFlags = BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A;
  draw.bindings = &bind;
  draw.numBindings = 1;

  // 17 consecutive views on the same framebuffer -> must merge into 1 render pass.
  WyvernViewPass views[17]{};
  for (int i = 0; i < 17; ++i) {
    views[i].fbh = 61;
    views[i].rect[2] = 4;
    views[i].rect[3] = 4;
    views[i].clearFlags = (i == 0) ? 1u : 0u;
    views[i].draws = &draw;
    views[i].numDraws = 1;
  }
  uint32_t executed = 0;
  CHECK(wyvern_vk_submit_views(ctx, views, 17, false, nullptr, &executed) && executed == 17);

  // Mid-gameplay texture update (staging ring) + destroy in-flight copy without vkDeviceWaitIdle.
  bgfx::Memory blueMem{blue, sizeof(blue)};
  bgfx::Rect r{0, 0, 4, 4};
  ctx->updateTexture({60}, 0, 0, r, 0, 1, 16, &blueMem);
  CHECK(wyvern_vk_submit_views(ctx, views, 1, false, nullptr, &executed) && executed == 1);

  auto batchStats = wyvern_vk_take_draw_stats(ctx);
  CHECK(batchStats.syncWaits == 0);
  CHECK(batchStats.stagingUploads >= 2);
  CHECK(batchStats.renderPasses == 2);   // 1 merged pass for 17 views + 1 pass for second submit
  CHECK(batchStats.passesMerged == 16);  // 16 consecutive views merged
  CHECK(batchStats.descCacheHits >= 16);
  CHECK(batchStats.bindSkips >= 16);
  CHECK(batchStats.pink == 0);

  // The game's magenta placeholder is counted, and a real update clears the mark.
  uint8_t magenta[64];
  for (unsigned i = 0; i < 64; ++i) magenta[i] = i % 4 == 1 ? 0 : 255;
  bgfx::Memory magentaMem{magenta, sizeof(magenta)};
  ctx->updateTexture({60}, 0, 0, r, 0, 1, 16, &magentaMem);
  CHECK(wyvern_vk_submit_views(ctx, views, 1, false, nullptr, &executed) && executed == 1);
  CHECK(wyvern_vk_take_draw_stats(ctx).pink == 1);
  ctx->updateTexture({60}, 0, 0, r, 0, 1, 16, &blueMem);
  CHECK(wyvern_vk_submit_views(ctx, views, 1, false, nullptr, &executed) && executed == 1);
  CHECK(wyvern_vk_take_draw_stats(ctx).pink == 0);

  // Verify updated texture actually rendered blue into FBO 61.
  uint8_t out[64]{};
  ctx->readTexture({61}, out, 0);
  CHECK(out[0] == 0 && out[1] == 0 && out[2] == 255 && out[3] == 255);

  // Destroy texture 60 while still referenced by last submission -> deferred destroy, 0 sync waits.
  wyvern_vk_take_draw_stats(ctx);
  ctx->createTexture({62}, &texMem, 0, 0);
  bind.handle = 62;
  CHECK(wyvern_vk_submit_views(ctx, views, 1, false, nullptr, &executed) && executed == 1);
  ctx->destroyTexture({62});
  auto destroyStats = wyvern_vk_take_draw_stats(ctx);
  CHECK(destroyStats.syncWaits == 0 && destroyStats.deferredDestroys >= 1);
  // Drain deferred destroy on subsequent submissions.
  bind.handle = 60;
  CHECK(wyvern_vk_submit_views(ctx, views, 1, false, nullptr, &executed) && executed == 1);
  CHECK(wyvern_vk_submit_views(ctx, views, 1, false, nullptr, &executed) && executed == 1);
  ctx->destroyFrameBuffer({61});
  ctx->destroyTexture({61});
  ctx->destroyTexture({60});
  ctx->destroyProgram({60});
  ctx->destroyShader({60});
  ctx->destroyShader({61});
  std::printf("[PASS] async staging ring, deferred destroy, 17->1 render pass merge (rp=%u merged=%u stg=%u def=%u desc_hit=%u bind_skip=%u)\n",
              batchStats.renderPasses, batchStats.passesMerged, batchStats.stagingUploads,
              destroyStats.deferredDestroys, batchStats.descCacheHits, batchStats.bindSkips);
}

static void uploadBurstResizeAndCacheSpread() {
  wyvern_vk_take_draw_stats(ctx);
  // 16 MiB each: all bypass the 8 MiB ring. The backlog must drain instead of growing without bound.
  constexpr uint16_t kSize = 2048;
  std::vector<uint8_t> pixels(size_t(kSize) * kSize * 4);
  texture(70, 67, kSize);
  bgfx::Memory mem{pixels.data(), uint32_t(pixels.size())};
  bgfx::Rect r{0, 0, kSize, kSize};
  for (int i = 1; i <= 6; ++i) {
    std::fill(pixels.begin(), pixels.end(), uint8_t(i * 40));
    ctx->updateTexture({70}, 0, 0, r, 0, 1, kSize * 4, &mem);
  }
  auto stats = wyvern_vk_take_draw_stats(ctx);
  CHECK(stats.stagingUploads == 6 && stats.syncWaits == 1);
  ctx->readTexture({70}, pixels.data(), 0);
  CHECK(pixels.front() == 240 && pixels.back() == 240);
  ctx->destroyTexture({70});

  // Resizing an MSAA attachment rebuilds its multisampled image inside the next frame.
  texture(71, 67, 4, 1, 1, false, nullptr, 0x3000);
  bgfx::Attachment att{};
  att.handle = {71};
  ctx->createFrameBuffer({71}, 1, &att);
  WyvernViewPass view{};
  view.fbh = 71;
  view.rect[2] = view.rect[3] = 8;
  view.clearFlags = 1;
  view.clearColor[0] = view.clearColor[3] = 1;
  view.clearColor[1] = view.clearColor[2] = 0;
  submit(&view);
  ctx->resizeTexture({71}, 8, 8, 1, 1);
  submit(&view);
  uint8_t out[8 * 8 * 4]{};
  ctx->readTexture({71}, out, 0);
  CHECK(out[0] == 255 && out[1] == 0 && out[255] == 255);

  // Dynamic UBOs keep one descriptor set per (program, non-UBO bindings) across varying UBO offsets.
  shader(72, ShaderStage::Vertex, R"(#version 310 es
uniform mat4 u_modelViewProj;
void main() {
  vec2 pos[3] = vec2[3](vec2(-1,-1),vec2(3,-1),vec2(-1,3));
  gl_Position = u_modelViewProj * vec4(pos[gl_VertexID],0.,1.);
}
)");
  shader(73, ShaderStage::Fragment, R"(#version 310 es
void main() { gl_FragColor = vec4(0., 1., 0., 1.); }
)");
  ctx->createProgram({72}, {72}, {73});
  constexpr unsigned kUnique = 24;
  WyvernDrawCall draws[kUnique * 2]{};
  for (unsigned i = 0; i < kUnique * 2; ++i) {
    auto &d = draws[i];
    d.program = 72;
    d.numVertices = 3;
    d.numInstances = 1;
    d.stateFlags = BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A;
    for (unsigned k = 0; k < 4; ++k) d.model[k * 5] = 1;
    d.model[0] = 1.0f + float(i % kUnique);
  }
  for (unsigned k = 0; k < 4; ++k) view.viewMat[k * 5] = view.projMat[k * 5] = 1;
  view.draws = draws;
  view.numDraws = kUnique * 2;
  wyvern_vk_take_draw_stats(ctx);
  uint32_t executed = 0;
  CHECK(wyvern_vk_submit_views(ctx, &view, 1, false, nullptr, &executed) && executed == kUnique * 2);
  stats = wyvern_vk_take_draw_stats(ctx);
  CHECK(stats.descCacheHits == kUnique * 2 - 1);
  ctx->readTexture({71}, out, 0);
  CHECK(out[0] == 0 && out[1] == 255);
  ctx->destroyFrameBuffer({71});
  ctx->destroyTexture({71});
  ctx->destroyProgram({72});
  ctx->destroyShader({72});
  ctx->destroyShader({73});
  std::puts("[PASS] upload backlog drains, MSAA target resizes, descriptor cache spreads");
}

// Partial dynamic buffer updates while the GPU may still read the buffer are staged and copied at the
// top of the next frame instead of waiting on the previous frame's fence.
static void inFlightPartialBufferUpdates() {
  shader(90, ShaderStage::Vertex, R"(#version 310 es
in vec2 a_position;
void main() { gl_Position = vec4(a_position, 0., 1.); }
)");
  shader(91, ShaderStage::Fragment, R"(#version 310 es
void main() { gl_FragColor = vec4(0., 1., 0., 1.); }
)");
  ctx->createProgram({90}, {90}, {91});
  for (uint16_t i = 0; i < 6; ++i) {
    texture(80 + i);
    bgfx::Attachment att{};
    att.handle = {uint16_t(80 + i)};
    ctx->createFrameBuffer({uint16_t(80 + i)}, 1, &att);
  }
  texture(86, 67, 4, 1, 1, false, nullptr, 0);
  float cover[] = {-1, -1, 3, -1, -1, 3};
  float outside[] = {4, 4, 5, 4, 4, 5};
  float both[12];
  std::memcpy(both, outside, sizeof(outside));
  std::memcpy(both + 6, outside, sizeof(outside));
  ctx->createDynamicVertexBuffer({90}, sizeof(both), 0);  // 24-byte updates are partial
  auto update = [](uint32_t offset, const void *data, uint32_t bytes) {
    bgfx::Memory mem{static_cast<uint8_t *>(const_cast<void *>(data)), bytes};
    ctx->updateDynamicVertexBuffer({90}, offset, bytes, &mem);
  };
  WyvernDrawCall draw{};
  draw.program = 90;
  draw.numVertices = 3;
  draw.numInstances = 1;
  draw.stateFlags = BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A;
  draw.streamMask = 1;
  draw.streams[0].vertexBuffer = 90;
  draw.streams[0].layoutHandle = 20;
  auto frame = [&](uint16_t fb) {
    WyvernViewPass v{};
    v.fbh = fb;
    v.rect[2] = v.rect[3] = 4;
    v.clearFlags = 1;
    v.clearColor[0] = v.clearColor[3] = 1;
    v.clearColor[1] = v.clearColor[2] = 0;
    v.draws = &draw;
    v.numDraws = 1;
    unsigned executed = 0;
    CHECK(wyvern_vk_submit_views(ctx, &v, 1, false, nullptr, &executed) && executed == 1);
  };

  update(0, outside, sizeof(outside));  // idle buffer: written in place
  wyvern_vk_take_draw_stats(ctx);
  frame(80);
  update(0, cover, sizeof(cover));  // frame 80 may still read it
  auto st = wyvern_vk_take_draw_stats(ctx);
  CHECK(st.bufWaits == 0 && st.bufStaged == 1);
  frame(81);

  // Overlapping updates in one frame apply in order, at odd offsets and sizes. -1.0f and 4.0f share
  // their low byte, so the second write turns the first into `cover`. The disjoint third update must
  // also queue behind the copies already pending for this buffer.
  update(0, outside, sizeof(outside));
  update(1, reinterpret_cast<uint8_t *>(cover) + 1, sizeof(cover) - 1);
  update(sizeof(cover), outside, sizeof(outside));
  st = wyvern_vk_take_draw_stats(ctx);
  CHECK(st.bufWaits == 0 && st.bufStaged == 3);
  frame(82);

  // A whole-buffer update after a queued partial one: the stale partial copy must not land on top.
  update(0, cover, sizeof(cover));
  update(0, both, sizeof(both));
  st = wyvern_vk_take_draw_stats(ctx);
  CHECK(st.bufWaits == 0);
  frame(83);

  // A one-shot upload flush (here forced by a texture readback) also executes queued buffer copies.
  // The buffer is then idle, so the next write goes in place and is not overwritten later.
  update(0, cover, sizeof(cover));
  uint8_t texels[64]{};
  bgfx::Memory texMem{texels, sizeof(texels)};
  bgfx::Rect r{0, 0, 4, 4};
  ctx->updateTexture({86}, 0, 0, r, 0, 1, 16, &texMem);
  ctx->readTexture({86}, texels, 0);
  wyvern_vk_take_draw_stats(ctx);
  update(0, outside, sizeof(outside));
  st = wyvern_vk_take_draw_stats(ctx);
  CHECK(st.bufWaits == 0 && st.bufStaged == 0);
  frame(84);

  // Destroying a buffer with queued copies cancels them; the replacement starts clean.
  update(0, cover, sizeof(cover));
  ctx->destroyDynamicVertexBuffer({90});
  ctx->createDynamicVertexBuffer({90}, sizeof(both), 0);
  update(0, outside, sizeof(outside));
  st = wyvern_vk_take_draw_stats(ctx);
  CHECK(st.bufWaits == 0 && st.bufStaged == 1);
  frame(85);

  const bool expectGreen[6] = {false, true, true, false, false, false};
  for (uint16_t i = 0; i < 6; ++i) {
    uint8_t px[64]{};
    ctx->readTexture({uint16_t(80 + i)}, px, 0);
    for (unsigned p = 0; p < 64; p += 4)
      CHECK(expectGreen[i] ? (px[p] == 0 && px[p + 1] == 255) : (px[p] == 255 && px[p + 1] == 0));
  }
  CHECK(!ctx->isDeviceRemoved());
  ctx->destroyDynamicVertexBuffer({90});
  for (uint16_t i = 0; i < 6; ++i) {
    ctx->destroyFrameBuffer({uint16_t(80 + i)});
    ctx->destroyTexture({uint16_t(80 + i)});
  }
  ctx->destroyTexture({86});
  ctx->destroyProgram({90});
  ctx->destroyShader({90});
  ctx->destroyShader({91});
  std::puts("[PASS] in-flight partial buffer updates staged without GPU waits (buf_wait=0), ordered, "
            "cancelled by full updates and destroy, flushed by one-shot uploads; earlier frame unchanged");
}

static void renderPassLoadStoreAndDeps() {
  // No render pass created anywhere in the suite may use ALL_COMMANDS subpass dependencies,
  // and no vertex-shader stage dependency should exist before any vertex shader samples textures.
  CHECK(renderPassAudit.created > 0);
  CHECK(renderPassAudit.allCommandsDeps == 0);
  CHECK(renderPassAudit.vertexDeps == 0);

  // Shaders for constant-Z / constant-color tests (near z=-0.5 red, far z=0.5 green).
  shader(100, ShaderStage::Vertex, R"(#version 310 es
void main() {
  vec2 pos[3] = vec2[3](vec2(-1,-1), vec2(3,-1), vec2(-1,3));
  gl_Position = vec4(pos[gl_VertexID], -0.5, 1.0);
}
)");
  shader(101, ShaderStage::Fragment, R"(#version 310 es
void main() { gl_FragColor = vec4(1.0, 0.0, 0.0, 1.0); }
)");
  shader(102, ShaderStage::Vertex, R"(#version 310 es
void main() {
  vec2 pos[3] = vec2[3](vec2(-1,-1), vec2(3,-1), vec2(-1,3));
  gl_Position = vec4(pos[gl_VertexID], 0.5, 1.0);
}
)");
  shader(103, ShaderStage::Fragment, R"(#version 310 es
void main() { gl_FragColor = vec4(0.0, 1.0, 0.0, 1.0); }
)");
  ctx->createProgram({100}, {100}, {101});  // red @ near z=-0.5
  ctx->createProgram({101}, {102}, {103});  // green @ far z=0.5

  auto makeDraw = [](uint16_t prog, uint64_t state) {
    WyvernDrawCall d{};
    d.program = prog;
    d.numVertices = 3;
    d.numInstances = 1;
    d.stateFlags = state;
    return d;
  };

  // Dummy textures for mid-frame blits that split render passes.
  texture(101);
  texture(102);
  WyvernBlit splitBlit{101, 102, 0, 0, 0, 0, 0, 0, 4, 4, 1, 0, 0};

  // 1. MSAA 4x single-pass: full clear folds into LOAD_OP_CLEAR, resolve uses LOAD_OP_DONT_CARE,
  //    and private multisample image uses STORE_OP_DONT_CARE.
  texture(100, 67, 4, 1, 1, false, nullptr, 0x3000);
  bgfx::Attachment msAtt{};
  msAtt.handle = {100};
  ctx->createFrameBuffer({100}, 1, &msAtt);
  {
    WyvernDrawCall draw = makeDraw(101, BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A);
    draw.hasScissor = true;
    draw.scissor[0] = 2; draw.scissor[1] = 0; draw.scissor[2] = 2; draw.scissor[3] = 4;
    WyvernViewPass v{};
    v.fbh = 100;
    v.clearFlags = 1;
    v.clearColor[0] = 1.0f; v.clearColor[1] = 0.0f; v.clearColor[2] = 0.0f; v.clearColor[3] = 1.0f;
    v.draws = &draw;
    v.numDraws = 1;
    renderPassAudit.reset();
    submit(&v, 1);
    CHECK(renderPassAudit.allCommandsDeps == 0);
    CHECK(renderPassAudit.colorLoadClear == 1 && renderPassAudit.colorLoadLoad == 0);
    CHECK(renderPassAudit.resolveLoadDontCare == 1 && renderPassAudit.msStoreDontCare == 1 &&
          renderPassAudit.msStoreStore == 0);
    uint8_t px[64]{};
    ctx->readTexture({100}, px, 0);
    CHECK(px[0] == 255 && px[1] == 0 && px[8] == 0 && px[9] == 255);
  }

  // 2. MSAA 4x split-pass: Pass 1 clears + draws left, mid-frame blit forces pass end,
  //    Pass 2 draws right WITHOUT clearing -> Pass 1 MUST store MSAA, Pass 2 loads and discards.
  {
    WyvernDrawCall leftRed = makeDraw(100, BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A);
    leftRed.hasScissor = true;
    leftRed.scissor[0] = 0; leftRed.scissor[1] = 0; leftRed.scissor[2] = 2; leftRed.scissor[3] = 4;
    WyvernDrawCall rightGreen = makeDraw(101, BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A);
    rightGreen.hasScissor = true;
    rightGreen.scissor[0] = 2; rightGreen.scissor[1] = 0; rightGreen.scissor[2] = 2; rightGreen.scissor[3] = 4;
    WyvernViewPass v[3]{};
    v[0].fbh = 100;
    v[0].clearFlags = 1;
    v[0].clearColor[0] = 0.0f; v[0].clearColor[1] = 0.0f; v[0].clearColor[2] = 1.0f; v[0].clearColor[3] = 1.0f;
    v[0].draws = &leftRed; v[0].numDraws = 1;
    v[1].blits = &splitBlit; v[1].numBlits = 1;
    v[2].fbh = 100;
    v[2].clearFlags = 0;
    v[2].draws = &rightGreen; v[2].numDraws = 1;
    renderPassAudit.reset();
    submit(v, 3);
    CHECK(renderPassAudit.allCommandsDeps == 0);
    CHECK(renderPassAudit.colorLoadClear == 1 && renderPassAudit.colorLoadLoad == 1);
    CHECK(renderPassAudit.msStoreStore == 1 && renderPassAudit.msStoreDontCare == 1);
    CHECK(renderPassAudit.resolveLoadDontCare == 2);
    uint8_t px[64]{};
    ctx->readTexture({100}, px, 0);
    CHECK(px[0] == 255 && px[1] == 0 && px[8] == 0 && px[9] == 255);
  }

  // 3. Write-only offscreen D24S8 depth (flags = 0x9000 = RT | RT_WRITE_ONLY).
  texture(103);
  texture(104, 87, 4, 1, 1, false, nullptr, 0x9000);
  bgfx::Attachment woAtt[2]{};
  woAtt[0].handle = {103};
  woAtt[1].handle = {104};
  ctx->createFrameBuffer({103}, 2, woAtt);
  {
    WyvernDrawCall draws[2] = {
        makeDraw(100, BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A | BGFX_STATE_WRITE_Z | BGFX_STATE_DEPTH_TEST_LESS),
        makeDraw(101, BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A | BGFX_STATE_DEPTH_TEST_LESS),
    };
    WyvernViewPass v{};
    v.fbh = 103;
    v.clearFlags = 3;  // color + depth only, no stencil
    v.clearColor[0] = v.clearColor[1] = v.clearColor[2] = 0.0f; v.clearColor[3] = 1.0f;
    v.draws = draws; v.numDraws = 2;
    renderPassAudit.reset();
    submit(&v, 1);
    CHECK(renderPassAudit.colorLoadClear == 1 && renderPassAudit.depthLoadClear == 1);
    CHECK(renderPassAudit.depthStoreDontCare == 1 && renderPassAudit.depthStoreStore == 0);
    CHECK(renderPassAudit.stencilLoadDontCare == 1 && renderPassAudit.stencilStoreDontCare == 1);
    uint8_t px[64]{};
    ctx->readTexture({103}, px, 0);
    CHECK(px[0] == 255 && px[1] == 0);
  }

  // 4. Write-only depth split across 2 passes: Pass 1 writes depth, Pass 2 reads depth without clearing.
  {
    WyvernDrawCall nearRed =
        makeDraw(100, BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A | BGFX_STATE_WRITE_Z | BGFX_STATE_DEPTH_TEST_LESS);
    WyvernDrawCall farGreen =
        makeDraw(101, BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A | BGFX_STATE_DEPTH_TEST_LESS);
    WyvernViewPass v[3]{};
    v[0].fbh = 103; v[0].clearFlags = 3; v[0].draws = &nearRed; v[0].numDraws = 1;
    v[1].blits = &splitBlit; v[1].numBlits = 1;
    v[2].fbh = 103; v[2].clearFlags = 0; v[2].draws = &farGreen; v[2].numDraws = 1;
    renderPassAudit.reset();
    submit(v, 3);
    CHECK(renderPassAudit.depthLoadClear == 1 && renderPassAudit.depthLoadLoad == 1);
    CHECK(renderPassAudit.depthStoreStore == 1 && renderPassAudit.depthStoreDontCare == 1);
    uint8_t px[64]{};
    ctx->readTexture({103}, px, 0);
    CHECK(px[0] == 255 && px[1] == 0);
  }

  // 5. Write-only depth split where Pass 2 full-clears depth -> both passes discard depth.
  {
    WyvernDrawCall nearRed =
        makeDraw(100, BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A | BGFX_STATE_WRITE_Z | BGFX_STATE_DEPTH_TEST_LESS);
    WyvernDrawCall farGreen =
        makeDraw(101, BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A | BGFX_STATE_DEPTH_TEST_LESS);
    WyvernViewPass v[3]{};
    v[0].fbh = 103; v[0].clearFlags = 3; v[0].draws = &nearRed; v[0].numDraws = 1;
    v[1].blits = &splitBlit; v[1].numBlits = 1;
    v[2].fbh = 103; v[2].clearFlags = 2; v[2].draws = &farGreen; v[2].numDraws = 1;
    renderPassAudit.reset();
    submit(v, 3);
    CHECK(renderPassAudit.depthLoadClear == 2 && renderPassAudit.depthLoadLoad == 0);
    CHECK(renderPassAudit.depthStoreDontCare == 2 && renderPassAudit.depthStoreStore == 0);
    uint8_t px[64]{};
    ctx->readTexture({103}, px, 0);
    CHECK(px[0] == 0 && px[1] == 255);
  }

  // 6. Shared depth texture across two different FBOs (103 and 107 both attach depth 104).
  texture(107);
  bgfx::Attachment sharedAtt[2]{};
  sharedAtt[0].handle = {107};
  sharedAtt[1].handle = {104};
  ctx->createFrameBuffer({107}, 2, sharedAtt);
  {
    WyvernDrawCall nearRed =
        makeDraw(100, BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A | BGFX_STATE_WRITE_Z | BGFX_STATE_DEPTH_TEST_LESS);
    WyvernDrawCall farGreen =
        makeDraw(101, BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A | BGFX_STATE_DEPTH_TEST_LESS);
    WyvernViewPass v[2]{};
    v[0].fbh = 103; v[0].clearFlags = 3; v[0].draws = &nearRed; v[0].numDraws = 1;
    v[1].fbh = 107; v[1].clearFlags = 1;
    v[1].clearColor[0] = 0.0f; v[1].clearColor[1] = 0.0f; v[1].clearColor[2] = 1.0f; v[1].clearColor[3] = 1.0f;
    v[1].draws = &farGreen; v[1].numDraws = 1;
    renderPassAudit.reset();
    submit(v, 2);
    CHECK(renderPassAudit.depthLoadClear == 1 && renderPassAudit.depthLoadLoad == 1);
    CHECK(renderPassAudit.depthStoreStore == 1 && renderPassAudit.depthStoreDontCare == 1);
    uint8_t px[64]{};
    ctx->readTexture({107}, px, 0);
    CHECK(px[0] == 0 && px[1] == 0 && px[2] == 255);  // green occluded by FBO 103's depth
  }

  // 7. Sampleable depth texture (flags = 0x1000, not write-only): must keep depthStore=STORE
  //    across frames unless overwritten in the same frame; unused stencil still discards.
  texture(105);
  texture(106, 87, 4, 1, 1, false, nullptr, 0x1000);
  bgfx::Attachment sampAtt[2]{};
  sampAtt[0].handle = {105};
  sampAtt[1].handle = {106};
  ctx->createFrameBuffer({105}, 2, sampAtt);
  {
    WyvernDrawCall nearRed =
        makeDraw(100, BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A | BGFX_STATE_WRITE_Z | BGFX_STATE_DEPTH_TEST_LESS);
    WyvernDrawCall farGreen =
        makeDraw(101, BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A | BGFX_STATE_DEPTH_TEST_LESS);
    WyvernViewPass f1{};
    f1.fbh = 105; f1.clearFlags = 3; f1.draws = &nearRed; f1.numDraws = 1;
    renderPassAudit.reset();
    submit(&f1, 1);
    CHECK(renderPassAudit.depthLoadClear == 1 && renderPassAudit.depthStoreStore == 1 &&
          renderPassAudit.depthStoreDontCare == 0);
    CHECK(renderPassAudit.stencilLoadDontCare == 1 && renderPassAudit.stencilStoreDontCare == 1);

    // Frame 2 tests against Frame 1's depth without clearing depth.
    WyvernViewPass f2{};
    f2.fbh = 105; f2.clearFlags = 0; f2.draws = &farGreen; f2.numDraws = 1;
    submit(&f2, 1);
    uint8_t px[64]{};
    ctx->readTexture({105}, px, 0);
    CHECK(px[0] == 255 && px[1] == 0);

    // Same-frame overwrite of sampleable depth allows Pass 1 to drop depth store.
    WyvernViewPass f3[3]{};
    f3[0].fbh = 105; f3[0].clearFlags = 3; f3[0].draws = &nearRed; f3[0].numDraws = 1;
    f3[1].blits = &splitBlit; f3[1].numBlits = 1;
    f3[2].fbh = 105; f3[2].clearFlags = 2; f3[2].draws = &farGreen; f3[2].numDraws = 1;
    renderPassAudit.reset();
    submit(f3, 3);
    CHECK(renderPassAudit.depthStoreDontCare == 1 && renderPassAudit.depthStoreStore == 1);
    ctx->readTexture({105}, px, 0);
    CHECK(px[0] == 0 && px[1] == 255);
  }

  // 8. Partial color clear must NOT fold into LOAD_OP_CLEAR (must preserve pixels outside rect).
  {
    WyvernViewPass fill{};
    fill.fbh = 103; fill.clearFlags = 1;
    fill.clearColor[0] = 1.0f; fill.clearColor[1] = 0.0f; fill.clearColor[2] = 0.0f; fill.clearColor[3] = 1.0f;
    submit(&fill, 1);
    WyvernViewPass part{};
    part.fbh = 103; part.clearFlags = 1;
    part.rect[0] = 2; part.rect[1] = 0; part.rect[2] = 2; part.rect[3] = 4;
    part.clearColor[0] = 0.0f; part.clearColor[1] = 1.0f; part.clearColor[2] = 0.0f; part.clearColor[3] = 1.0f;
    renderPassAudit.reset();
    submit(&part, 1);
    CHECK(renderPassAudit.colorLoadLoad == 1 && renderPassAudit.colorLoadClear == 0);
    uint8_t px[64]{};
    ctx->readTexture({103}, px, 0);
    CHECK(px[0] == 255 && px[1] == 0 && px[8] == 0 && px[9] == 255);
  }

  // 9. A vertex shader sampling a render target adds explicit barriers, never a pass dependency
  //    that makes later vertex work wait (pipelines stay compatible when this starts mid-game).
  shader(104, ShaderStage::Vertex, R"(#version 310 es
uniform sampler2D s_vtex;
out vec4 v_col;
void main() {
  vec2 pos[3] = vec2[3](vec2(-1,-1), vec2(3,-1), vec2(-1,3));
  gl_Position = vec4(pos[gl_VertexID], 0.0, 1.0);
  v_col = textureLod(s_vtex, vec2(0.5), 0.0);
}
)");
  shader(105, ShaderStage::Fragment, R"(#version 310 es
in vec4 v_col;
void main() { gl_FragColor = v_col; }
)");
  ctx->createProgram({102}, {104}, {105});
  ctx->createUniform({102}, bgfx::UniformType::Sampler, 1, "s_vtex");
  uint32_t vunit = 0;
  ctx->updateUniform(102, &vunit, sizeof(vunit));
  {
    WyvernDrawBinding vbind{0, 3, 103};
    WyvernDrawCall vdraw = makeDraw(102, BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A);
    vdraw.bindings = &vbind;
    vdraw.numBindings = 1;
    WyvernViewPass v[2]{};
    v[0].fbh = 103; v[0].clearFlags = 1;
    v[0].clearColor[0] = 0.0f; v[0].clearColor[1] = 0.0f; v[0].clearColor[2] = 1.0f; v[0].clearColor[3] = 1.0f;
    v[1].fbh = 107; v[1].clearFlags = 1;
    v[1].clearColor[0] = 1.0f; v[1].clearColor[1] = 0.0f; v[1].clearColor[2] = 0.0f; v[1].clearColor[3] = 1.0f;
    v[1].draws = &vdraw; v[1].numDraws = 1;
    renderPassAudit.reset();
    submit(v, 2);
    CHECK(renderPassAudit.allCommandsDeps == 0 && renderPassAudit.vertexDeps == 0);
    CHECK(renderPassAudit.vertexBarriers == 2);  // once when first seen, once after FBO 103's pass
    uint8_t px[64]{};
    ctx->readTexture({107}, px, 0);
    CHECK(px[0] == 0 && px[1] == 0 && px[2] == 255);
    renderPassAudit.reset();
    submit(v, 2);
    CHECK(renderPassAudit.vertexBarriers == 1);
  }

  for (uint16_t fb : {uint16_t(100), uint16_t(103), uint16_t(105), uint16_t(107)})
    ctx->destroyFrameBuffer({fb});
  for (uint16_t t : {uint16_t(100), uint16_t(101), uint16_t(102), uint16_t(103),
                     uint16_t(104), uint16_t(105), uint16_t(106), uint16_t(107)})
    ctx->destroyTexture({t});
  for (uint16_t p : {uint16_t(100), uint16_t(101), uint16_t(102)}) ctx->destroyProgram({p});
  for (uint16_t s = 100; s <= 105; ++s) ctx->destroyShader({s});
  ctx->destroyUniform({102});
  std::puts("[PASS] render pass load/store ops (MSAA, depth/stencil, partial clear, shared depth) and narrow pass dependencies");
}

// Verify dynamic UBO per-draw offsets, per-shader UBO cache invalidation, uniform name aliasing,
// persistent descriptor sets across frames, and descriptor epoch invalidation on texture/program destroy.
static void dynamicUboPersistentDescAndUniformCache() {
  shader(110, ShaderStage::Vertex, R"(#version 310 es
uniform mat4 u_modelViewProj;
void main() {
  vec2 pos[3] = vec2[3](vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
  gl_Position = u_modelViewProj * vec4(pos[gl_VertexID], 0.0, 1.0);
}
)", {{"u_modelViewProj", bgfx::UniformType::Mat4, 1}});
  shader(111, ShaderStage::Fragment, R"(#version 310 es
uniform highp sampler2D s_base;
uniform vec4 u_tint;
void main() {
  gl_FragColor = texture(s_base, vec2(0.5)) * u_tint;
}
)", {{"s_base", bgfx::UniformType::Sampler, 1, 0, 0}, {"u_tint", bgfx::UniformType::Vec4, 1}});
  ctx->createProgram({110}, {110}, {111});
  ctx->createUniform({110}, bgfx::UniformType::Vec4, 1, "u_tint");
  ctx->createUniform({111}, bgfx::UniformType::Vec4, 1, "u_tint");  // alias sharing same name

  uint8_t white[64], blue[64];
  for (unsigned i = 0; i < 64; i += 4) {
    white[i] = 255; white[i + 1] = 255; white[i + 2] = 255; white[i + 3] = 255;
    blue[i] = 0;    blue[i + 1] = 0;    blue[i + 2] = 255;  blue[i + 3] = 255;
  }
  bgfx::Memory whiteMem{white, sizeof(white)};
  bgfx::Memory blueMem{blue, sizeof(blue)};
  texture(110, 67, 4, 1, 1, false, &whiteMem, BGFX_SAMPLER_POINT);
  texture(111, 67, 4, 1, 1, false, nullptr, 0x1000);
  bgfx::Attachment att{};
  att.handle = {111};
  ctx->createFrameBuffer({111}, 1, &att);

  static const float kQuadColors[4][4] = {
      {1.0f, 0.0f, 0.0f, 1.0f},  // (0,0) red
      {0.0f, 1.0f, 0.0f, 1.0f},  // (2,0) green
      {0.0f, 0.0f, 1.0f, 1.0f},  // (0,2) blue
      {1.0f, 1.0f, 0.0f, 1.0f},  // (2,2) yellow
  };
  WyvernDrawBinding bind{0, 3, 110, BGFX_SAMPLER_POINT};
  WyvernDrawCall draws[4]{};
  for (uint32_t q = 0; q < 4; ++q) {
    auto &d = draws[q];
    d.program = 110;
    d.numVertices = 3;
    d.numInstances = 1;
    d.stateFlags = BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A;
    d.bindings = &bind;
    d.numBindings = 1;
    d.hasScissor = true;
    d.scissor[0] = (q & 1) ? 2 : 0;
    d.scissor[1] = (q & 2) ? 2 : 0;
    d.scissor[2] = 2;
    d.scissor[3] = 2;
    d.uniformBegin = q;
    d.applyUniforms = [](bgfx::RendererContextI *vk, const WyvernDrawCall &call) {
      // Alternate between aliased handles 110 and 111 for the same uniform name "u_tint".
      const uint16_t handle = (call.uniformBegin & 1) ? 111u : 110u;
      vk->updateUniform(handle, kQuadColors[call.uniformBegin], 16);
    };
  }
  WyvernViewPass view{};
  view.fbh = 111;
  view.rect[2] = view.rect[3] = 4;
  view.clearFlags = 1;
  view.draws = draws;
  view.numDraws = 4;

  // Submit 4 frames: frames 0 and 1 populate both FrameSync descriptor pools; frames 2 and 3 must
  // hit 100% in the persistent descriptor cache with zero re-allocations.
  uint32_t executed = 0;
  for (int f = 0; f < 2; ++f) {
    wyvern_vk_take_draw_stats(ctx);
    CHECK(wyvern_vk_submit_views(ctx, &view, 1, false, nullptr, &executed) && executed == 4);
    auto st = wyvern_vk_take_draw_stats(ctx);
    CHECK(st.descCacheHits == 3);
  }
  for (int f = 0; f < 2; ++f) {
    wyvern_vk_take_draw_stats(ctx);
    CHECK(wyvern_vk_submit_views(ctx, &view, 1, false, nullptr, &executed) && executed == 4);
    auto st = wyvern_vk_take_draw_stats(ctx);
    CHECK(st.descCacheHits == 4);
  }
  uint8_t out[64]{};
  ctx->readTexture({111}, out, 0);
  // Check each 2x2 quadrant has its exact per-draw dynamic UBO + aliased uniform color.
  CHECK(out[0] == 255 && out[1] == 0   && out[2] == 0);    // (0,0) red
  CHECK(out[8] == 0   && out[9] == 255 && out[10] == 0);   // (2,0) green
  CHECK(out[32] == 0  && out[33] == 0  && out[34] == 255); // (0,2) blue
  CHECK(out[40] == 255 && out[41] == 255 && out[42] == 0); // (2,2) yellow

  // Recreate texture 110 with blue pixels: descriptorEpoch_ must invalidate persistent caches cleanly.
  texture(110, 67, 4, 1, 1, false, &blueMem, BGFX_SAMPLER_POINT);
  const float whiteTint[4] = {1.0f, 1.0f, 1.0f, 1.0f};
  ctx->updateUniform(110, whiteTint, 16);
  draws[0].applyUniforms = nullptr;
  draws[0].hasScissor = false;
  view.numDraws = 1;
  CHECK(wyvern_vk_submit_views(ctx, &view, 1, false, nullptr, &executed) && executed == 1);
  ctx->readTexture({111}, out, 0);
  CHECK(out[0] == 0 && out[1] == 0 && out[2] == 255 && out[3] == 255);

  // Clean up, exercising FlatHandleTable erase on high/sparse handles too.
  ctx->createUniform({1000}, bgfx::UniformType::Vec4, 1, "u_sparse_test");
  ctx->updateUniform(1000, whiteTint, 16);
  ctx->destroyUniform({1000});
  ctx->destroyFrameBuffer({111});
  ctx->destroyTexture({111});
  ctx->destroyTexture({110});
  ctx->destroyProgram({110});
  ctx->destroyShader({110});
  ctx->destroyShader({111});
  ctx->destroyUniform({110});
  ctx->destroyUniform({111});
  std::puts("[PASS] dynamic UBO offsets, persistent descriptor cache across frames, alias uniforms, epoch reset");
}

// GL tolerates all of these. None may stop the good draws of the same frame or end the renderer.
static void badInputsAreSkipped() {
  texture(120);
  texture(121, 67, 4, 1, 1, false, nullptr, 0x3000);
  bgfx::Attachment att{};
  att.handle = {120};
  ctx->createFrameBuffer({120}, 1, &att);
  shader(120, ShaderStage::Vertex, R"(#version 310 es
void main() {
  vec2 pos[3] = vec2[3](vec2(-1,-1),vec2(3,-1),vec2(-1,3));
  gl_Position = vec4(pos[gl_VertexID],0.,1.);
}
)");
  shader(121, ShaderStage::Fragment, R"(#version 310 es
void main() { gl_FragColor = vec4(0., 1., 0., 1.); }
)");
  shader(122, ShaderStage::Fragment, R"(#version 310 es
uniform sampler2D s_tex;
void main() { gl_FragColor = texture(s_tex, vec2(0.5)) + vec4(1., 0., 0., 1.); }
)");
  ctx->createProgram({120}, {120}, {121});
  ctx->createProgram({121}, {120}, {122});
  ctx->createProgram({122}, {120}, {999});  // shader never compiled

  WyvernDrawBinding self{};
  self.type = 3;
  self.handle = 120;
  WyvernDrawCall draws[4]{};
  for (auto &d : draws) {
    d.numVertices = 3;
    d.stateFlags = BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A;
    d.bindings = &self;
    d.numBindings = 1;
  }
  draws[0].program = 120;  // own target bound but never sampled: must draw
  draws[1].program = 121;  // really samples its own target: skipped
  draws[2].program = 122;  // broken program: skipped
  draws[3].program = 121;  // vertex buffer that does not exist: skipped
  draws[3].streamMask = 1;
  draws[3].streams[0].vertexBuffer = 999;
  WyvernDrawCall noProgram{};
  noProgram.compute = true;
  noProgram.program = 999;
  WyvernBlit blit{999, 121, 0, 0, 0, 0, 0, 0, 4, 4, 1, 0, 0};

  WyvernViewPass views[4]{};
  views[0].fbh = 999;  // framebuffer that does not exist
  views[0].clearFlags = 1;
  views[1].fbh = 120;
  views[1].blits = &blit;
  views[1].numBlits = 1;
  views[1].draws = draws;
  views[1].numDraws = 4;
  views[2].draws = &noProgram;
  views[2].numDraws = 1;
  views[2].fbh = 120;
  views[3].fbh = 120;
  views[3].numDraws = 1;  // no draw data
  for (int frame = 0; frame < 4; ++frame) {
    uint32_t executed = 0;
    CHECK(wyvern_vk_submit_views(ctx, views, 4, false, nullptr, &executed) && executed == 1);
    CHECK(!ctx->isDeviceRemoved());
  }
  uint8_t px[64]{};
  ctx->readTexture({120}, px, 0);
  CHECK(px[0] == 0 && px[1] == 255);

  // A target that is invalid once must work as soon as its textures are.
  bgfx::Attachment mrt[2]{};
  mrt[0].handle = {120};
  mrt[1].handle = {123};
  ctx->createFrameBuffer({121}, 2, mrt);
  texture(123);
  WyvernViewPass late{};
  late.fbh = 121;
  late.clearFlags = 1;
  late.clearColor[0] = 1;
  submit(&late);
  ctx->readTexture({123}, px, 0);
  CHECK(px[0] == 255 && !ctx->isDeviceRemoved());

  // Unsupported or malformed resources: skipped, and drawing goes on.
  uint8_t junk[28] = {'n', 'o'};
  bgfx::Memory bad{junk, sizeof(junk)};
  ctx->createTexture({124}, &bad, 0, 0);
  ctx->createShader({124}, &bad);
  bgfx::Memory small{junk, 4};
  ctx->updateTexture({123}, 0, 0, bgfx::Rect{0, 0, 4, 4}, 0, 1, 16, &small);
  CHECK(!ctx->isDeviceRemoved());
  submit(&late);

  for (uint16_t id : {120, 121}) ctx->destroyFrameBuffer({id});
  for (uint16_t id : {120, 121, 122}) ctx->destroyProgram({id});
  for (uint16_t id : {120, 121, 122}) ctx->destroyShader({id});
  for (uint16_t id : {120, 121, 123}) ctx->destroyTexture({id});
  std::puts("[PASS] bad draws, blits, dispatches, targets and resources are skipped, the renderer stays alive");
}

static void nonFatalShaderFailureAndCustomVaryings() {
  // 1. Broken GLSL syntax, corrupt blob, varying mismatch, and failed compute shader must NOT set deviceRemoved_.
  const auto badVsBlob = buildBgfxShaderBlob(ShaderStage::Vertex, 5, 0xbad1u, {},
                                             "#version 310 es\nvoid main() { THIS_IS_INVALID( }\n");
  bgfx::Memory badVsMem{const_cast<uint8_t *>(badVsBlob.data()), unsigned(badVsBlob.size())};
  ctx->createShader({200}, &badVsMem);
  CHECK(!wyvern_vk_has_shader(ctx, {200}));
  CHECK(!ctx->isDeviceRemoved());
  CHECK(std::strstr(wyvern_vk_last_error(), "glslang parse failed") != nullptr);

  // Repeating the same bad shader logs once and stays non-fatal.
  ctx->createShader({201}, &badVsMem);
  CHECK(!wyvern_vk_has_shader(ctx, {201}));
  CHECK(!ctx->isDeviceRemoved());

  // Corrupt binary blob.
  uint8_t junk[12] = {'B', 'A', 'D', '!', 1, 2, 3, 4, 5, 6, 7, 8};
  bgfx::Memory junkMem{junk, sizeof(junk)};
  ctx->createShader({202}, &junkMem);
  CHECK(!wyvern_vk_has_shader(ctx, {202}));
  CHECK(!ctx->isDeviceRemoved());

  // Valid FS + failed VS -> program fails non-fatally.
  shader(203, ShaderStage::Fragment, "#version 310 es\nprecision highp float; out vec4 c; void main(){ c = vec4(1.0,0.0,0.0,1.0); }\n");
  ctx->createProgram({200}, {200}, {203});
  CHECK(!wyvern_vk_has_program(ctx, {200}));
  CHECK(!ctx->isDeviceRemoved());

  // Varying mismatch between valid VS and FS -> linkVaryings fails non-fatally.
  shader(204, ShaderStage::Vertex, "#version 310 es\nprecision highp float; in vec3 a_position; out vec2 v_a; void main(){ v_a = a_position.xy; gl_Position = vec4(a_position, 1.0); }\n");
  shader(205, ShaderStage::Fragment, "#version 310 es\nprecision highp float; in vec4 v_missing; out vec4 c; void main(){ c = v_missing; }\n");
  ctx->createProgram({201}, {204}, {205});
  CHECK(!wyvern_vk_has_program(ctx, {201}));
  CHECK(!ctx->isDeviceRemoved());

  // Broken compute shader + program -> non-fatal.
  const auto badCsBlob = buildBgfxShaderBlob(ShaderStage::Compute, 3, 0xbad2u, {},
                                             "#version 310 es\nvoid main(){ syntax error; }\n");
  bgfx::Memory badCsMem{const_cast<uint8_t *>(badCsBlob.data()), unsigned(badCsBlob.size())};
  ctx->createShader({206}, &badCsMem);
  ctx->createProgram({202}, {206}, BGFX_INVALID_HANDLE);
  CHECK(!wyvern_vk_has_program(ctx, {202}));
  CHECK(!ctx->isDeviceRemoved());

  // 2. Custom shader using #ifdef uniforms, struct/matrix/array varyings, and identifiers containing "main".
  shader(210, ShaderStage::Vertex, R"(#version 310 es
precision highp float;
#define GAIN 1.0
#ifdef ENABLE_BLUE
uniform vec4 u_mainColor;
#else
uniform vec4 u_mainColor;
#endif
struct Pack { vec2 rg; mat2 scale; };
in vec3 a_position;
out vec4 v_unused[2];
out Pack v_pack;
out vec2 v_ba[2];
struct Domain { vec4 main; };
vec4 helper_main(vec4 v) { Domain d; d.main = v; return d.main; }
void main(void) {
  v_unused[0] = vec4(0.0);
  v_unused[1] = vec4(0.0);
  v_pack.rg = vec2(0.0, GAIN);
  v_pack.scale = mat2(1.0);
  v_ba[0] = vec2(0.0, 1.0);
  v_ba[1] = vec2(0.0, 0.0);
  gl_Position = helper_main(vec4(a_position.xy, 0.0, 1.0));
}
)");
  shader(211, ShaderStage::Fragment, R"(#version 310 es
precision highp float;
struct Pack { vec2 rg; mat2 scale; };
in vec2 v_ba[2];
in Pack v_pack;
out vec4 o_col;
void main() {
  vec2 rg = v_pack.scale * v_pack.rg;
  o_col = vec4(rg.x, rg.y, v_ba[0].x, v_ba[0].y);
}
)");
  ctx->createProgram({210}, {210}, {211});
  CHECK(wyvern_vk_has_program(ctx, {210}));
  CHECK(!ctx->isDeviceRemoved());

  // Submit one frame mixing failed compute, failed graphics draws, and the valid custom-varying draw.
  texture(210, 67, 4, 1, 1, false, nullptr, 0x3000);
  bgfx::Attachment att{};
  att.handle = {210};
  ctx->createFrameBuffer({210}, 1, &att);

  float verts[9] = {-1, -1, 0, 3, -1, 0, -1, 3, 0};
  bgfx::Memory vmem{reinterpret_cast<uint8_t *>(verts), sizeof(verts)};
  ctx->createVertexBuffer({210}, &vmem, {210}, 0);
  WyvernRdVertexLayout layout{};
  layout.hash = 0x210u;
  layout.stride = 12;
  std::fill_n(layout.attributes, 19, uint16_t(0xffff));
  layout.attributes[0] = (6 << 3) | 2;  // 3x float a_position
  wyvern_vk_register_rd_vertex_layout(ctx, 210, layout);

  WyvernDrawCall draws[4]{};
  draws[0].compute = true;
  draws[0].program = 202;  // failed compute
  draws[0].groups[0] = draws[0].groups[1] = draws[0].groups[2] = 1;

  for (int i : {1, 2, 3}) {
    draws[i].stateFlags = BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A;
    draws[i].numVertices = 3;
    draws[i].numInstances = 1;
    draws[i].streamMask = 1;
    draws[i].streams[0] = {0, 210, 210};
  }
  draws[1].program = 200;  // failed shader program
  draws[2].program = 201;  // varying-mismatch program
  draws[3].program = 210;  // valid custom-varying program

  WyvernViewPass vp{};
  vp.fbh = 210;
  vp.clearFlags = 1;
  vp.clearColor[0] = 1.0f;  // red clear
  vp.clearColor[3] = 1.0f;
  vp.draws = draws;
  vp.numDraws = 4;

  wyvern_vk_take_draw_stats(ctx);
  uint32_t executed = 0;
  CHECK(wyvern_vk_submit_views(ctx, &vp, 1, false, nullptr, &executed));
  CHECK(!ctx->isDeviceRemoved());
  CHECK(executed == 1);
  const auto st = wyvern_vk_take_draw_stats(ctx);
  CHECK(st.pipeline == 3 && st.rejected == 3);

  uint8_t px[64]{};
  ctx->readTexture({210}, px, 0);
  for (unsigned p = 0; p < 64; p += 4) {
    CHECK(px[p] == 0 && px[p + 1] == 255 && px[p + 2] == 0 && px[p + 3] == 255);
  }

  ctx->destroyVertexBuffer({210});
  ctx->destroyFrameBuffer({210});
  ctx->destroyTexture({210});
  for (uint16_t p : {uint16_t(200), uint16_t(201), uint16_t(202), uint16_t(210)}) ctx->destroyProgram({p});
  for (uint16_t s : {uint16_t(200), uint16_t(201), uint16_t(202), uint16_t(203), uint16_t(204),
                     uint16_t(205), uint16_t(206), uint16_t(210), uint16_t(211)}) ctx->destroyShader({s});
  std::puts("[PASS] non-fatal shader/program failures keep rendering; custom #ifdef + array/matrix/struct varyings render green");
}

// The old-Mali workarounds, forced on for the desktop driver.
static void armQuirks() {
  shader(100, ShaderStage::Vertex, R"(#version 310 es
void main() {
  vec2 pos[3] = vec2[3](vec2(-1,-1), vec2(3,-1), vec2(-1,3));
  gl_Position = vec4(pos[gl_VertexID], 0.0, 1.0);
}
)");
  shader(101, ShaderStage::Fragment, R"(#version 310 es
void main() { gl_FragColor = vec4(0.0, 1.0, 0.0, 1.0); }
)");
  ctx->createProgram({100}, {100}, {101});
  texture(100, 67, 4, 1, 1, false, nullptr, 0x3000);  // asks for MSAA 4x
  texture(103);
  texture(104, 87, 4, 1, 1, false, nullptr, 0x9000);  // write-only D24S8
  texture(105);
  texture(106);
  bgfx::Attachment ms{};
  ms.handle = {100};
  ctx->createFrameBuffer({100}, 1, &ms);
  bgfx::Attachment att[2]{};
  att[0].handle = {103};
  att[1].handle = {104};
  ctx->createFrameBuffer({103}, 2, att);

  WyvernDrawCall draw{};
  draw.program = 100;
  draw.numVertices = 3;
  draw.numInstances = 1;
  draw.stateFlags = BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A;
  uint8_t px[64]{};

  WyvernViewPass v{};
  v.fbh = 100;
  v.clearFlags = 1;
  v.draws = &draw;
  v.numDraws = 1;
  renderPassAudit.reset();
  submit(&v);
  ctx->readTexture({100}, px, 0);
  CHECK(px[0] == 0 && px[1] == 255);

  // Depth clear with unused stencil: both CLEAR.
  draw.stateFlags |= BGFX_STATE_WRITE_Z | BGFX_STATE_DEPTH_TEST_LESS;
  v.fbh = 103;
  v.clearFlags = 3;
  v.clearDepth = 1.0f;
  renderPassAudit.reset();
  submit(&v);
  CHECK(renderPassAudit.depthLoadClear == 1 && renderPassAudit.stencilLoadClear == 1);

  // Depth carried across a split with unused stencil: both LOAD.
  WyvernBlit split{105, 106, 0, 0, 0, 0, 0, 0, 4, 4, 1, 0, 0};
  WyvernViewPass three[3]{v, {}, v};
  three[1].blits = &split;
  three[1].numBlits = 1;
  three[2].clearFlags = 0;
  renderPassAudit.reset();
  submit(three, 3);
  CHECK(renderPassAudit.depthLoadLoad == 1 && renderPassAudit.stencilLoadLoad == 1);
  CHECK(renderPassAudit.depthLoadClear == 1 && renderPassAudit.stencilLoadClear == 1);

  // Stencil without a depth test gets the always-pass depth test and still masks correctly.
  WyvernDrawCall stencil[2] = {draw, draw};
  stencil[0].stateFlags = stencil[1].stateFlags = BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A;
  const uint32_t common = BGFX_STENCIL_FUNC_REF(1) | BGFX_STENCIL_FUNC_RMASK(0xff) |
                          BGFX_STENCIL_OP_FAIL_S_KEEP | BGFX_STENCIL_OP_FAIL_Z_KEEP;
  stencil[0].stencil = common | BGFX_STENCIL_TEST_ALWAYS | BGFX_STENCIL_OP_PASS_Z_REPLACE;
  stencil[0].hasScissor = true;
  stencil[0].scissor[2] = 2;
  stencil[0].scissor[3] = 4;
  stencil[1].stencil = common | BGFX_STENCIL_TEST_EQUAL | BGFX_STENCIL_OP_PASS_Z_KEEP;
  WyvernViewPass s{};
  s.fbh = 103;
  s.clearFlags = 7;
  s.clearColor[0] = s.clearColor[1] = 0.0f;
  s.clearColor[2] = s.clearColor[3] = 1.0f;
  s.clearDepth = 1.0f;
  s.draws = stencil;
  s.numDraws = 2;  // mark the left half, then paint only where marked
  renderPassAudit.reset();
  submit(&s);
  CHECK(renderPassAudit.stencilDiscardWorkarounds == 2);
  ctx->readTexture({103}, px, 0);
  CHECK(px[0] == 0 && px[1] == 255 && px[8] == 0 && px[9] == 0 && px[10] == 255);

  ctx->destroyFrameBuffer({100});
  ctx->destroyFrameBuffer({103});
  for (uint16_t t : {100, 103, 104, 105, 106}) ctx->destroyTexture({t});
  ctx->destroyProgram({100});
  ctx->destroyShader({100});
  ctx->destroyShader({101});
  std::puts("[PASS] forced Arm quirks: matching depth/stencil load ops, stencil workaround");
}

static void rangeAllocator() {
  wyvern::vk::RangeAllocator r(1024);
  VkDeviceSize a = 0, b = 0, c = 0, d = 0;
  CHECK(r.allocate(100, 1, a) && a == 0);
  CHECK(r.allocate(100, 256, b) && b == 256);  // skips ahead to the alignment
  CHECK(r.allocate(156, 1, c) && c == 100);    // and the gap stays usable
  CHECK(!r.allocate(669, 1, d) && r.allocate(668, 1, d) && d == 356);
  r.release(b, 100);
  r.release(a, 100);
  r.release(d, 668);
  CHECK(!r.empty());
  r.release(c, 156);  // joins both neighbours
  CHECK(r.empty() && r.allocate(1024, 1, a) && a == 0);
  std::puts("[PASS] range allocator aligns, reuses gaps and joins freed neighbours");
}

// Whole updates of a buffer the GPU may still read go to its spare, never through a staging copy. Every frame
// keeps its own target, checked at the end. lavapipe's submit blocks until the frame before last is done, so
// two pending frames cannot be produced here.
static void inFlightWholeBufferUpdates() {
  shader(92, ShaderStage::Vertex, R"(#version 310 es
in vec2 a_position;
void main() { gl_Position = vec4(a_position, 0., 1.); }
)");
  shader(93, ShaderStage::Fragment, R"(#version 310 es
void main() { gl_FragColor = vec4(0., 1., 0., 1.); }
)");
  ctx->createProgram({92}, {92}, {93});
  constexpr uint16_t kFrames = 12;
  float cover[] = {-1, -1, 3, -1, -1, 3};
  float outside[] = {4, 4, 5, 4, 4, 5};
  ctx->createDynamicVertexBuffer({92}, sizeof(cover), 0);  // drawn every other frame
  ctx->createDynamicVertexBuffer({93}, sizeof(cover), 0);  // drawn every frame
  for (uint16_t i = 0; i < kFrames; ++i) {
    texture(200 + i, 67, 64);
    bgfx::Attachment att{};
    att.handle = {uint16_t(200 + i)};
    ctx->createFrameBuffer({uint16_t(200 + i)}, 1, &att);
  }
  WyvernDrawCall draws[2]{};
  for (auto &d : draws) {
    d.program = 92;
    d.numVertices = 3;
    d.stateFlags = BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A;
    d.streamMask = 1;
    d.streams[0].layoutHandle = 20;
  }
  draws[0].streams[0].vertexBuffer = 93;
  draws[1].streams[0].vertexBuffer = 92;
  auto covers = [](unsigned i) { return i % 4 < 2; };
  // A costly pass into another target keeps each frame in flight during the next updates. The discard stops
  // lavapipe from skipping the overdraw.
  shader(94, ShaderStage::Fragment, R"(#version 310 es
void main() {
  float a = gl_FragCoord.x;
  for (int i = 0; i < 64; ++i) a = fract(a * 1.37 + 0.1);
  if (a > 2.0) discard;
  gl_FragColor = vec4(a);
}
)");
  ctx->createProgram({94}, {92}, {94});
  bgfx::Memory still{reinterpret_cast<uint8_t *>(cover), sizeof(cover)};
  ctx->createVertexBuffer({94}, &still, BGFX_INVALID_HANDLE, 0);
  texture(212, 67, 256);
  bgfx::Attachment ballastAtt{};
  ballastAtt.handle = {212};
  ctx->createFrameBuffer({212}, 1, &ballastAtt);
  WyvernDrawCall ballast = draws[0];
  ballast.streams[0].vertexBuffer = 94;
  ballast.program = 94;
  ballast.numInstances = 100;
  wyvern_vk_take_draw_stats(ctx);
  for (uint16_t i = 0; i < kFrames; ++i) {
    bgfx::Memory mem{reinterpret_cast<uint8_t *>(covers(i) ? cover : outside), sizeof(cover)};
    ctx->updateDynamicVertexBuffer({93}, 0, mem.size, &mem);
    if (i % 2 == 0) ctx->updateDynamicVertexBuffer({92}, 0, mem.size, &mem);
    draws[0].numInstances = draws[1].numInstances = 1;
    WyvernViewPass views[2]{};
    views[0].fbh = 212;
    views[0].rect[2] = views[0].rect[3] = 256;
    views[0].draws = &ballast;
    views[0].numDraws = 1;
    auto &v = views[1];
    v.fbh = 200 + i;
    v.rect[2] = v.rect[3] = 64;
    v.clearFlags = 1;
    v.clearColor[0] = v.clearColor[3] = 1;
    v.clearColor[1] = v.clearColor[2] = 0;
    v.draws = draws;
    v.numDraws = i % 2 ? 1 : 2;
    unsigned executed = 0;
    CHECK(wyvern_vk_submit_views(ctx, views, 2, false, nullptr, &executed) && executed == v.numDraws + 1);
  }
  const auto st = wyvern_vk_take_draw_stats(ctx);
  CHECK(st.bufStaged == 0 && st.bufWaits == 0 && st.syncWaits == 0);
  std::vector<uint8_t> px(64 * 64 * 4);
  for (uint16_t i = 0; i < kFrames; ++i) {
    ctx->readTexture({uint16_t(200 + i)}, px.data(), 0);
    // Buffer 93 alone decides odd frames; on even frames both hold the same triangle.
    for (size_t p = 0; p < px.size(); p += 4)
      CHECK(covers(i) ? (px[p] == 0 && px[p + 1] == 255) : (px[p] == 255 && px[p + 1] == 0));
  }
  ctx->destroyVertexBuffer({94});
  ctx->destroyProgram({94});
  ctx->destroyShader({94});
  ctx->destroyFrameBuffer({212});
  ctx->destroyTexture({212});
  ctx->destroyDynamicVertexBuffer({92});
  ctx->destroyDynamicVertexBuffer({93});
  for (uint16_t i = 0; i < kFrames; ++i) {
    ctx->destroyFrameBuffer({uint16_t(200 + i)});
    ctx->destroyTexture({uint16_t(200 + i)});
  }
  ctx->destroyProgram({92});
  ctx->destroyShader({92});
  ctx->destroyShader({93});
  std::puts("[PASS] whole buffer updates in flight use the spare: no staging copy, every frame keeps its pixels");
}

// A world load fills the staging ring and then queues many small textures: they must not drain the GPU.
static void manySmallOverflowUploads() {
  constexpr uint16_t first = 300, count = 300, big = 299, kSize = 1024;
  std::vector<uint8_t> pixels(size_t(kSize) * kSize * 4, 7);
  texture(big, 67, kSize);
  for (uint16_t i = 0; i < count; ++i) texture(first + i);
  submit(nullptr, 0);
  wyvern_vk_take_draw_stats(ctx);
  bgfx::Memory whole{pixels.data(), uint32_t(pixels.size())};
  for (int i = 0; i < 2; ++i) ctx->updateTexture({big}, 0, 0, {0, 0, kSize, kSize}, 0, 1, kSize * 4, &whole);
  auto fill = [](uint16_t i, uint8_t frame) {
    uint8_t px[64];
    for (unsigned p = 0; p < 64; p += 4) {
      px[p] = uint8_t(i), px[p + 1] = uint8_t(i >> 8), px[p + 2] = frame, px[p + 3] = 255;
    }
    bgfx::Memory mem{px, sizeof(px)};
    ctx->updateTexture({uint16_t(first + i)}, 0, 0, {0, 0, 4, 4}, 0, 1, 16, &mem);
  };
  for (uint16_t i = 0; i < count; ++i) fill(i, 1);
  CHECK(wyvern_vk_take_draw_stats(ctx).syncWaits == 0);
  submit(nullptr, 0);
  for (uint16_t i = 0; i < count; i += 2) fill(i, 2);  // the first frame may still be copying
  submit(nullptr, 0);
  submit(nullptr, 0);
  for (uint16_t i = 0; i < count; ++i) {
    uint8_t px[64]{};
    ctx->readTexture({uint16_t(first + i)}, px, 0);
    for (unsigned p = 0; p < 64; p += 4)
      CHECK(px[p] == uint8_t(i) && px[p + 1] == uint8_t(i >> 8) && px[p + 2] == (i % 2 ? 1 : 2));
    ctx->destroyTexture({uint16_t(first + i)});
  }
  ctx->destroyTexture({big});
  std::puts("[PASS] hundreds of overflow uploads queue without a GPU wait and keep their contents");
}

// Drivers may allow only 4096 live VkDeviceMemory objects; a world with a big add-on needs more resources.
static void manyResourcesShareMemory() {
  constexpr uint16_t first = 1000, count = 3000;
  auto make = [](uint16_t id, uint8_t salt) {
    uint8_t px[4 * 4 * 4];
    for (unsigned i = 0; i < sizeof(px); i += 4) {
      px[i] = uint8_t(id); px[i + 1] = uint8_t(id >> 8); px[i + 2] = salt; px[i + 3] = 255;
    }
    bgfx::Memory mem{px, sizeof(px)};
    texture(id, 67, 4, 1, 1, false, &mem, 0);
  };
  auto check = [](uint16_t id, uint8_t salt) {
    uint8_t px[4 * 4 * 4]{};
    ctx->readTexture({id}, px, 0);
    for (unsigned i = 0; i < sizeof(px); i += 4)
      CHECK(px[i] == uint8_t(id) && px[i + 1] == uint8_t(id >> 8) && px[i + 2] == salt);
  };
  const float vertices[64]{};
  bgfx::Memory vb{reinterpret_cast<uint8_t *>(const_cast<float *>(vertices)), sizeof(vertices)};
  for (uint16_t i = 0; i < count; ++i) {
    make(first + i, 1);
    ctx->createVertexBuffer({uint16_t(first + i)}, &vb, BGFX_INVALID_HANDLE, 0);
  }
  CHECK(!ctx->isDeviceRemoved());
  CHECK(wyvern_vk_take_draw_stats(ctx).memAllocs < 100);
  // Free every other one and refill the holes: neighbours must keep their pixels.
  for (uint16_t i = 0; i < count; i += 2) ctx->destroyTexture({uint16_t(first + i)});
  for (uint16_t i = 0; i < count; i += 2) make(first + i, 2);
  for (uint16_t i = 0; i < count; i += 37) check(first + i, i % 2 ? 1 : 2);
  for (uint16_t i = 0; i < count; ++i) {
    ctx->destroyTexture({uint16_t(first + i)});
    ctx->destroyVertexBuffer({uint16_t(first + i)});
  }
  std::puts("[PASS] 6000 live buffers and textures share a few memory blocks and keep their contents");
}

int main() {
  rangeAllocator();
  static unsigned timed = 0;
  WyvernCaps caps{};
  caps.gpuTime = [](int64_t ns, bool) { if (ns > 0) ++timed; };
  caps.maxTier = wyvern::vk::WyvernTier::Tier1_Vk11;
  caps.enableValidation = true;
  caps.disableMsaa = false;
  caps.decodeRgba = [](uintptr_t, unsigned id, const uint8_t *, size_t bytes, unsigned w, unsigned h,
                       uint8_t *rgba) {
    CHECK(bytes == wyvern::vk::formats[id].size(w, h));
    ++decoded;
    std::memset(rgba, 255, w * h * 4);
    return true;
  };
  ctx = wyvern_vk_create(nullptr, &caps);
  CHECK(ctx);
  offscreen();
  textures();
  compute();
  graphics();
  transformedAtlas();
  scaledInputs();
  batchingAndAsyncUploads();
  uploadBurstResizeAndCacheSpread();
  inFlightPartialBufferUpdates();
  inFlightWholeBufferUpdates();
  manySmallOverflowUploads();
  dynamicUboPersistentDescAndUniformCache();
  renderPassLoadStoreAndDeps();
  badInputsAreSkipped();
  nonFatalShaderFailureAndCustomVaryings();
  manyResourcesShareMemory();
  CHECK(timed > 0);
  wyvern_vk_destroy(ctx);
  caps.forceArmQuirks = true;
  ctx = wyvern_vk_create(nullptr, &caps);
  CHECK(ctx);
  armQuirks();
  wyvern_vk_destroy(ctx);
}

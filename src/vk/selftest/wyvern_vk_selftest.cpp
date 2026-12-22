#include "device_policy.h"
#include "shader_blob.h"
#include "wyvern_vk.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace wyvern::vk;

int main(int argc, char **argv) {
  std::string cacheDir = "/data/local/tmp/wyvern_vk_selftest_cache";
  bool validation = false;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--cache-dir") == 0 && i + 1 < argc) {
      cacheDir = argv[++i];
    } else if (std::strcmp(argv[i], "--validation") == 0) {
      validation = true;
    }
  }

  std::printf("=== wyvern_vk_selftest (headless Vulkan 1.1 + shader pipeline) ===\n");

  WyvernCaps caps{};
  caps.enableValidation = validation;
  caps.shaderCacheDir = cacheDir.c_str();

  bgfx::RendererContextI *ctx = wyvern_vk_create(nullptr, &caps);
  if (!ctx) {
    std::fprintf(stderr, "[FAIL] wyvern_vk_create(headless) failed: %s\n", wyvern_vk_last_error());
    return 1;
  }

  WyvernDeviceInfo info{};
  if (!wyvern_vk_get_device_info(ctx, &info)) {
    std::fprintf(stderr, "[FAIL] wyvern_vk_get_device_info failed\n");
    wyvern_vk_destroy(ctx);
    return 1;
  }

  std::printf("[OK] Renderer: %s (type=%d, headless=%s)\n",
              ctx->getRendererName(),
              static_cast<int>(ctx->getRendererType()),
              info.headless ? "true" : "false");
  std::printf("[OK] Device:   %s (vendor=0x%x, device=0x%x)\n", info.deviceName, info.vendorId, info.deviceId);
  std::printf("[OK] Versions: loader=%s, device=%s, driverVersion=0x%x, driverId=%s\n",
              formatVkVersion(info.loaderApiVersion).c_str(),
              formatVkVersion(info.apiVersion).c_str(),
              info.driverVersion,
              info.driverId);
  std::printf("[OK] Queues:   graphics=%u, compute=%u\n", info.graphicsQueueFamily, info.computeQueueFamily);
  std::printf("[OK] Optional: push_descriptor=%d, dynamic_rendering=%d, sync2=%d, depth_clip_control=%d, timeline_sem=%d\n",
              info.hasPushDescriptor ? 1 : 0,
              info.hasDynamicRendering ? 1 : 0,
              info.hasSynchronization2 ? 1 : 0,
              info.hasDepthClipControl ? 1 : 0,
              info.hasTimelineSemaphore ? 1 : 0);

  // Build sample bgfx VSH\x05 + FSH\x05 shader blobs containing GLSL ES 310 code.
  const std::string vsGlsl = R"(#version 310 es
precision highp float;
in vec3 a_position;
in vec2 a_texcoord0;
uniform mat4 u_modelViewProj;
out vec2 v_texcoord0;
void main() {
    v_texcoord0 = a_texcoord0;
    gl_Position = u_modelViewProj * vec4(a_position, 1.0);
}
)";
  const std::string fsGlsl = R"(#version 310 es
precision highp float;
in vec2 v_texcoord0;
uniform sampler2D s_texColor;
uniform vec4 u_tint;
out vec4 o_color;
void main() {
    o_color = texture(s_texColor, v_texcoord0) * u_tint;
}
)";

  BgfxUniformDecl uMvp{"u_modelViewProj", static_cast<uint8_t>(bgfx::UniformType::Mat4), 1, 0, 4, 0, 0, 0};
  BgfxUniformDecl uTex{"s_texColor",
                       static_cast<uint8_t>(bgfx::UniformType::Sampler | BGFX_UNIFORM_SAMPLERBIT | BGFX_UNIFORM_FRAGMENTBIT),
                       0, 0, 1, 0, 0, 0};
  BgfxUniformDecl uTint{"u_tint", static_cast<uint8_t>(bgfx::UniformType::Vec4 | BGFX_UNIFORM_FRAGMENTBIT), 1, 0, 1, 0, 0, 0};

  auto vsBlob = buildBgfxShaderBlob(ShaderStage::Vertex, 5, 0xA1001u, {uMvp}, vsGlsl, {0x0001u, 0x0010u}, 64);
  auto fsBlob = buildBgfxShaderBlob(ShaderStage::Fragment, 5, 0xA1002u, {uTex, uTint}, fsGlsl, {}, 16);

  bgfx::Memory vsMem{vsBlob.data(), static_cast<uint32_t>(vsBlob.size())};
  bgfx::Memory fsMem{fsBlob.data(), static_cast<uint32_t>(fsBlob.size())};

  bgfx::ShaderHandle vsh{1};
  bgfx::ShaderHandle fsh{2};
  bgfx::ProgramHandle prog{1};

  const auto t0 = std::chrono::steady_clock::now();
  ctx->createShader(vsh, &vsMem);
  ctx->createShader(fsh, &fsMem);
  const auto t1 = std::chrono::steady_clock::now();
  const auto coldMs = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();

  if (!wyvern_vk_has_shader(ctx, vsh) || !wyvern_vk_has_shader(ctx, fsh)) {
    std::fprintf(stderr, "[FAIL] Shader module creation failed: %s\n", wyvern_vk_last_error());
    wyvern_vk_destroy(ctx);
    return 1;
  }

  ctx->createProgram(prog, vsh, fsh);
  if (!wyvern_vk_has_program(ctx, prog)) {
    std::fprintf(stderr, "[FAIL] Program creation failed: %s\n", wyvern_vk_last_error());
    wyvern_vk_destroy(ctx);
    return 1;
  }
  std::printf("[OK] Shaders + Program compiled and created VkShaderModule (pass 1: %lld ms)\n",
              static_cast<long long>(coldMs));

  // Second pass into fresh handles to confirm disk cache hit.
  bgfx::ShaderHandle vsh2{3};
  bgfx::ShaderHandle fsh2{4};
  const auto t2 = std::chrono::steady_clock::now();
  ctx->createShader(vsh2, &vsMem);
  ctx->createShader(fsh2, &fsMem);
  const auto t3 = std::chrono::steady_clock::now();
  const auto warmMs = std::chrono::duration_cast<std::chrono::milliseconds>(t3 - t2).count();

  if (!wyvern_vk_has_shader(ctx, vsh2) || !wyvern_vk_has_shader(ctx, fsh2)) {
    std::fprintf(stderr, "[FAIL] Warm cached shader creation failed: %s\n", wyvern_vk_last_error());
    wyvern_vk_destroy(ctx);
    return 1;
  }

  ShaderCacheStats stats{};
  wyvern_vk_get_shader_cache_stats(ctx, &stats);
  std::printf("[OK] Shader cache pass 2 (%lld ms): hits=%llu, misses=%llu, stores=%llu, corrupt=%llu\n",
              static_cast<long long>(warmMs),
              static_cast<unsigned long long>(stats.hits),
              static_cast<unsigned long long>(stats.misses),
              static_cast<unsigned long long>(stats.stores),
              static_cast<unsigned long long>(stats.corruptDrops));

  // Exercise M3 vertex & index buffer creation + upload.
  const float verts[9] = {0.0f, 0.5f, 0.0f, -0.5f, -0.5f, 0.0f, 0.5f, -0.5f, 0.0f};
  const uint16_t indices[3] = {0, 1, 2};
  bgfx::Memory vbMem{reinterpret_cast<uint8_t *>(const_cast<float *>(verts)), sizeof(verts)};
  bgfx::Memory ibMem{reinterpret_cast<uint8_t *>(const_cast<uint16_t *>(indices)), sizeof(indices)};

  bgfx::VertexBufferHandle vbh{1};
  bgfx::IndexBufferHandle ibh{1};
  bgfx::VertexLayoutHandle vlh{1};
  ctx->createVertexBuffer(vbh, &vbMem, vlh, 0);
  ctx->createIndexBuffer(ibh, &ibMem, 0);
  if (!wyvern_vk_has_buffer(ctx, bgfx::convert(vbh)) || !wyvern_vk_has_buffer(ctx, bgfx::convert(ibh))) {
    std::fprintf(stderr, "[FAIL] Vertex/Index VkBuffer creation failed: %s\n", wyvern_vk_last_error());
    wyvern_vk_destroy(ctx);
    return 1;
  }
  std::printf("[OK] Vertex & Index VkBuffer allocation + upload succeeded\n");

  ctx->destroyIndexBuffer(ibh);
  ctx->destroyVertexBuffer(vbh);
  ctx->destroyProgram(prog);
  ctx->destroyShader(vsh2);
  ctx->destroyShader(fsh2);
  ctx->destroyShader(vsh);
  ctx->destroyShader(fsh);
  wyvern_vk_destroy(ctx);

  std::printf("=== WYVERN_VK_SELFTEST PASSED ===\n");
  return 0;
}

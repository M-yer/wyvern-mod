#include "device_policy.h"
#include "shader_blob.h"
#include "shader_cache.h"
#include "shader_interface.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <unistd.h>
#include <vector>

using namespace wyvern::vk;

#define CHECK(expr)                                                                                 \
  do {                                                                                              \
    if (!(expr)) {                                                                                  \
      std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " failed: " #expr << "\n";           \
      std::exit(1);                                                                                 \
    }                                                                                               \
  } while (0)

namespace {

constexpr uint32_t kSpirvMagic = 0x07230203u;

void testShaderBlobParseAndErrors() {
  const std::string vs = "#version 310 es\nvoid main(){ gl_Position = vec4(0.0); }\n";
  std::vector<BgfxUniformDecl> uniforms;
  BgfxUniformDecl uMvp{};
  uMvp.name = "u_modelViewProj";
  uMvp.rawType = static_cast<uint8_t>(bgfx::UniformType::Mat4);
  uMvp.num = 1;
  uMvp.regIndex = 0;
  uMvp.regCount = 4;
  uniforms.push_back(uMvp);

  const auto blob = buildBgfxShaderBlob(ShaderStage::Vertex, 5, 0x12345678u, uniforms, vs, {0x0001u, 0x0010u}, 64);
  BgfxShaderBlob parsed{};
  std::string err;
  CHECK(parseBgfxShaderBlob(blob.data(), blob.size(), parsed, err));
  CHECK(parsed.stage == ShaderStage::Vertex);
  CHECK(parsed.version == 5);
  CHECK(parsed.hashIn == 0x12345678u);
  CHECK(parsed.hashOut == 0x12345678u);
  CHECK(parsed.uniforms.size() == 1);
  CHECK(parsed.uniforms[0].name == "u_modelViewProj");
  CHECK(!parsed.payloadIsSpirv);
  CHECK(parsed.attrIds.size() == 2);
  CHECK(parsed.uniformBufferSize == 64);

  // Malformed magic rejected cleanly.
  auto bad = blob;
  bad[0] = 'X';
  CHECK(!parseBgfxShaderBlob(bad.data(), bad.size(), parsed, err));
  CHECK(!err.empty());

  // Legacy VSH v4 rejected cleanly.
  auto oldVer = blob;
  oldVer[3] = 4;
  CHECK(!parseBgfxShaderBlob(oldVer.data(), oldVer.size(), parsed, err));

  // Truncated blob rejected cleanly.
  CHECK(!parseBgfxShaderBlob(blob.data(), 10, parsed, err));

  std::cout << "[PASS] testShaderBlobParseAndErrors\n";
}

void testCompileGlslEs310VertexAndFragmentPair() {
  const std::string vsSrc = R"(#version 310 es
precision highp float;
in vec3 a_position;
in vec2 a_texcoord0;
in vec4 a_color0;

uniform mat4 u_modelViewProj;
uniform vec4 u_fogColor;

out vec2 v_texcoord0;
out vec4 v_color0;

void main() {
    v_texcoord0 = a_texcoord0;
    v_color0 = a_color0 * u_fogColor;
    gl_Position = u_modelViewProj * vec4(a_position, 1.0);
}
)";

  const std::string fsSrc = R"(#version 310 es
precision highp float;
in vec2 v_texcoord0;
in vec4 v_color0;

uniform sampler2D s_texColor;
uniform vec4 u_tint;

out vec4 o_color;

void main() {
    vec4 tex = texture(s_texColor, v_texcoord0);
    o_color = tex * v_color0 * u_tint;
}
)";

  BgfxUniformDecl uMvp{"u_modelViewProj", static_cast<uint8_t>(bgfx::UniformType::Mat4), 1, 0, 4, 0, 0, 0};
  BgfxUniformDecl uFog{"u_fogColor", static_cast<uint8_t>(bgfx::UniformType::Vec4), 1, 4, 1, 0, 0, 0};
  BgfxUniformDecl uTex{"s_texColor", static_cast<uint8_t>(bgfx::UniformType::Sampler | BGFX_UNIFORM_SAMPLERBIT | BGFX_UNIFORM_FRAGMENTBIT), 0, 0, 1, 0, 0, 0};
  BgfxUniformDecl uTint{"u_tint", static_cast<uint8_t>(bgfx::UniformType::Vec4 | BGFX_UNIFORM_FRAGMENTBIT), 1, 0, 1, 0, 0, 0};

  const auto vsBlob = buildBgfxShaderBlob(ShaderStage::Vertex, 5, 0x1111u, {uMvp, uFog}, vsSrc, {0x0001u, 0x0010u, 0x0004u}, 80);
  const auto fsBlob = buildBgfxShaderBlob(ShaderStage::Fragment, 5, 0x2222u, {uTex, uTint}, fsSrc, {}, 16);

  CompiledShader vsOut{};
  CompiledShader fsOut{};
  std::string err;

  if (!compileBgfxShaderBlob(vsBlob.data(), vsBlob.size(), nullptr, vsOut, err)) {
    std::cerr << "VS compile failed: " << err << "\n";
    CHECK(false);
  }
  if (!compileBgfxShaderBlob(fsBlob.data(), fsBlob.size(), nullptr, fsOut, err)) {
    std::cerr << "FS compile failed: " << err << "\n";
    CHECK(false);
  }

  CHECK(vsOut.stage == ShaderStage::Vertex);
  CHECK(vsOut.uniformBinding == kBgfxVertexUniformBinding);
  CHECK(vsOut.spirv.size() >= 16 && vsOut.spirv[0] == kSpirvMagic);
  CHECK(vsOut.rewrittenGlsl.find("binding = 0) uniform bgfx_Uniforms") != std::string::npos);

  CHECK(fsOut.stage == ShaderStage::Fragment);
  CHECK(fsOut.uniformBinding == kBgfxFragmentUniformBinding);
  CHECK(fsOut.spirv.size() >= 16 && fsOut.spirv[0] == kSpirvMagic);
  CHECK(fsOut.rewrittenGlsl.find("binding = 48) uniform bgfx_Uniforms") != std::string::npos);
  CHECK(fsOut.rewrittenGlsl.find("binding = 64) uniform sampler2D s_texColor") != std::string::npos);

  std::cout << "[PASS] testCompileGlslEs310VertexAndFragmentPair (VS=" << (vsOut.spirv.size() * 4)
            << "B SPIR-V, FS=" << (fsOut.spirv.size() * 4) << "B SPIR-V)\n";
}

void testLegacyGlslEs100AndCompute() {
  const std::string legacyFs = R"(#version 100
precision mediump float;
varying vec2 v_uv;
uniform sampler2D s_diffuse;
uniform vec4 u_mul;
void main() {
    gl_FragColor = texture2D(s_diffuse, v_uv) * u_mul;
}
)";
  const auto fsBlob = buildBgfxShaderBlob(ShaderStage::Fragment, 5, 0x3333u, {}, legacyFs);
  CompiledShader fsOut{};
  std::string err;
  if (!compileBgfxShaderBlob(fsBlob.data(), fsBlob.size(), nullptr, fsOut, err)) {
    std::cerr << "Legacy FS compile failed: " << err << "\n";
    CHECK(false);
  }
  CHECK(fsOut.spirv.size() >= 16 && fsOut.spirv[0] == kSpirvMagic);
  CHECK(fsOut.rewrittenGlsl.find("bgfx_FragColor") != std::string::npos);

  const std::string csSrc = R"(#version 310 es
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;
layout(std430, set = 0, binding = 1) buffer OutBuf { vec4 data[]; };
uniform vec4 u_scale;
void main() {
    uint idx = gl_GlobalInvocationID.x;
    data[idx] = u_scale;
}
)";
  const auto csBlob = buildBgfxShaderBlob(ShaderStage::Compute, 3, 0x4444u, {}, csSrc);
  CompiledShader csOut{};
  if (!compileBgfxShaderBlob(csBlob.data(), csBlob.size(), nullptr, csOut, err)) {
    std::cerr << "CS compile failed: " << err << "\n";
    CHECK(false);
  }
  CHECK(csOut.stage == ShaderStage::Compute);
  CHECK(csOut.spirv.size() >= 16 && csOut.spirv[0] == kSpirvMagic);

  std::cout << "[PASS] testLegacyGlslEs100AndCompute\n";
}

void testRenderDragonTranslation() {
  std::string error, glsl;
  std::vector<uint32_t> words;
  for (unsigned count = 1; count <= 8; ++count) {
    std::string src = "#extension GL_EXT_draw_buffers : require\nuniform vec4 colors[8]; void main(){";
    for (unsigned i = 0; i < count; ++i)
      src += "gl_FragData [ " + std::to_string(i) + " ] = colors[" + std::to_string(i) + "];";
    CHECK(compileGlslEsToSpirv(src + "}", ShaderStage::Fragment, {}, words, glsl, error));
    CHECK(glsl.find("gl_FragData") == std::string::npos);
    CHECK(glsl.find("#extension") == std::string::npos);
    for (unsigned i = 0; i <= count; ++i)
      CHECK((glsl.find("layout(location = " + std::to_string(i) + ") out highp vec4") != std::string::npos) ==
            (i < count));
  }

  const std::string effects = R"(#version 100
#extension GL_EXT_shader_texture_lod : require
#extension GL_EXT_frag_depth : require
precision mediump float; varying vec2 uv;
uniform sampler2DShadow depth; uniform samplerCube env;
uniform sampler2D base;
uniform Settings
{
  vec4 tint;
} settings;
void main() {
  // gl_FragData[1] must not create another attachment.
  vec4 color = textureCubeLodEXT(env, vec3(uv,1.), 1.) + texture2DGradEXT(base,uv,dFdx(uv),dFdy(uv));
  gl_FragData[ 2 ] = settings.tint * color * shadow2DEXT(depth, vec3(uv,0.5));
  gl_FragColor = gl_FrontFacing ? gl_FragCoord : vec4(0.);
  gl_FragDepthEXT = gl_FragCoord.z;
})";
  CHECK(compileGlslEsToSpirv(effects, ShaderStage::Fragment, {}, words, glsl, error));
  CHECK(glsl.find("layout(location = 1) out") == std::string::npos);
  CHECK(glsl.find("layout(location = 2) out") != std::string::npos);
  CHECK(glsl.find("std140, set = 0, binding = 49") != std::string::npos);
  CHECK(glsl.find("gl_FragDepthEXT") == std::string::npos);
  CHECK(glsl.find("wyvernHeight - gl_FragCoord.y") != std::string::npos);
  CHECK(glsl.find("wyvernFragCoord()") != std::string::npos);
  CHECK(glsl.find("wyvernDFdx(") != std::string::npos);
  CHECK(glsl.find("wyvernDFdy(") != std::string::npos);
  CHECK(glsl.find("gl_FrontFacing") != std::string::npos);

  const auto fxBlob = buildBgfxShaderBlob(ShaderStage::Fragment, 5, 0x2223u, {}, effects);
  CompiledShader fxCompiled{};
  CHECK(compileBgfxShaderBlob(fxBlob.data(), fxBlob.size(), nullptr, fxCompiled, error));
  CHECK(fxCompiled.usesFragCoord && fxCompiled.usesDerivatives);

  const std::string vs = R"(attribute vec3 pos; varying vec4 unused; varying vec2 uv;
void main(){ gl_Position=vec4(pos,1.); uv=pos.xy; unused=vec4(1.); })";
  std::vector<uint32_t> vertex, patched;
  CHECK(compileGlslEsToSpirv(vs, ShaderStage::Vertex, {}, vertex, glsl, error));
  CHECK(glsl.find("wyvernRotation") != std::string::npos);
  Varyings outputs, inputs;
  CHECK(readVaryings(vertex, ShaderStage::Vertex, outputs));
  CHECK(readVaryings(words, ShaderStage::Fragment, inputs));
  CHECK(linkVaryings(outputs, inputs, vertex, patched, error));
  CHECK(!patched.empty() && patched != vertex);
  CHECK(readVaryings(patched, ShaderStage::Vertex, outputs));
  CHECK(linkVaryings(outputs, inputs, patched, vertex, error));
  CHECK(vertex.empty());
  inputs.at(0).type++;
  CHECK(!linkVaryings(outputs, inputs, patched, vertex, error));
  inputs.at(0).name = "missing";
  CHECK(!linkVaryings(outputs, inputs, patched, vertex, error));
  std::cout << "[PASS] testRenderDragonTranslation\n";
}

void testShaderDiskCache() {
  const std::string cacheDir = "./.host_shader_cache_test_" + std::to_string(getpid());
  const std::string driverA = makeDriverId(0x13b5, 0x9091, 0x200001, makeVkVersion(1, 1, 177));
  const std::string driverB = makeDriverId(0x5143, 0x0740, 0x512000, makeVkVersion(1, 3, 275));
  CHECK(driverA != driverB);

  ShaderDiskCache cacheA(cacheDir, driverA);

  const std::string vsSrc = R"(#version 310 es
in vec3 a_pos;
uniform mat4 u_mvp;
void main() { gl_Position = u_mvp * vec4(a_pos, 1.0); }
)";
  const auto blob = buildBgfxShaderBlob(ShaderStage::Vertex, 5, 0x5555u, {}, vsSrc);

  CompiledShader first{};
  std::string err;
  CHECK(compileBgfxShaderBlob(blob.data(), blob.size(), &cacheA, first, err));
  CHECK(!first.fromCache);
  CHECK(cacheA.stats().misses == 1 && cacheA.stats().hits == 0 && cacheA.stats().stores == 1);

  // Second compile with same blob + driver -> cache hit with identical SPIR-V.
  CompiledShader second{};
  CHECK(compileBgfxShaderBlob(blob.data(), blob.size(), &cacheA, second, err));
  CHECK(second.fromCache);
  CHECK(second.spirv == first.spirv);
  CHECK(cacheA.stats().hits == 1);

  // Different driver ID -> cache miss, stores separate entry.
  ShaderDiskCache cacheB(cacheDir, driverB);
  CompiledShader third{};
  CHECK(compileBgfxShaderBlob(blob.data(), blob.size(), &cacheB, third, err));
  CHECK(!third.fromCache);
  CHECK(cacheA.entryPath(first.blobHash) != cacheB.entryPath(third.blobHash));

  // Corrupt cache file -> safely dropped and regenerated.
  {
    std::ofstream corrupt(cacheA.entryPath(first.blobHash), std::ios::binary | std::ios::trunc);
    const char junk[] = "CORRUPTED_DATA";
    corrupt.write(junk, sizeof(junk));
  }
  CompiledShader fourth{};
  CHECK(compileBgfxShaderBlob(blob.data(), blob.size(), &cacheA, fourth, err));
  CHECK(!fourth.fromCache);
  CHECK(fourth.spirv == first.spirv);
  CHECK(cacheA.stats().corruptDrops == 1);

  // Cleanup test files.
  std::remove(cacheA.entryPath(first.blobHash).c_str());
  std::remove(cacheB.entryPath(third.blobHash).c_str());
  rmdir(cacheDir.c_str());

  std::cout << "[PASS] testShaderDiskCache\n";
}

void testVulkan11DevicePolicy() {
  // Owner's phone: Mali-G57 MC2, Vulkan 1.1.177, NO dynamic_rendering / sync2 / push_descriptor / depth_clip_control.
  DeviceProbeInput mali{};
  mali.deviceName = "Mali-G57 MC2";
  mali.vendorId = 0x13b5;
  mali.apiVersion = makeVkVersion(1, 1, 177);
  mali.deviceType = 1;  // integrated
  mali.requireSurface = true;
  mali.hasGraphicsQueue = true;
  mali.hasPresentQueue = true;
  mali.hasSwapchainExt = true;
  mali.hasPushDescriptor = false;
  mali.hasDynamicRendering = false;
  mali.hasSynchronization2 = false;
  mali.hasDepthClipControl = false;
  mali.hasTimelineSemaphore = true;

  const auto maliRes = evaluateVulkan11Device(mali);
  CHECK(maliRes.eligible);

  // Vulkan 1.0 device must fail with clear API version reason.
  DeviceProbeInput vk10 = mali;
  vk10.deviceName = "OldGPU";
  vk10.apiVersion = makeVkVersion(1, 0, 99);
  const auto vk10Res = evaluateVulkan11Device(vk10);
  CHECK(!vk10Res.eligible);
  CHECK(vk10Res.reason.find("1.0.99") != std::string::npos);
  CHECK(vk10Res.reason.find("1.1.0") != std::string::npos);
  CHECK(vk10Res.reason.find("VK_KHR_maintenance1") != std::string::npos);
  DeviceProbeInput vk10m = vk10;
  vk10m.hasMaintenance1 = true;
  CHECK(evaluateVulkan11Device(vk10m).eligible);
  CHECK(resolveCapabilityTier(vk10m).tier != WyvernTier::None);
  CHECK(!evaluateVulkan11Device(vk10m, makeVkVersion(1, 2, 0)).eligible);
  CHECK(vk10Res.reason.find("OldGPU") != std::string::npos);
  CHECK(vk10Res.reason.find("vendor=0x") != std::string::npos && vk10Res.reason.find("driver=0x") != std::string::npos);

  // Missing VK_KHR_swapchain fails when windowed, succeeds headless.
  DeviceProbeInput noSwap = mali;
  noSwap.hasSwapchainExt = false;
  noSwap.requireSurface = true;
  CHECK(!evaluateVulkan11Device(noSwap).eligible);
  CHECK(evaluateVulkan11Device(noSwap).reason.find("VK_KHR_swapchain") != std::string::npos);

  noSwap.requireSurface = false;
  CHECK(evaluateVulkan11Device(noSwap).eligible);

  // Missing graphics queue fails even headless.
  DeviceProbeInput noGfx = noSwap;
  noGfx.hasGraphicsQueue = false;
  CHECK(!evaluateVulkan11Device(noGfx).eligible);

  std::cout << "[PASS] testVulkan11DevicePolicy\n";
}

void testCustomPackRewriterAndVaryings() {
  std::string err, glsl;
  std::vector<uint32_t> vsWords, fsWords, patched;

  // 1. Preprocessor scopes (#define, #ifdef/#else, dead-branch uniform, struct before uniform).
  const std::string ppFs = R"(#version 310 es
#extension GL_EXT_shader_texture_lod : require
precision highp float;
#define NUM_TAPS 3
#define USE_WARM_TINT 1
struct Palette { vec4 base; vec4 accent; };
uniform Palette u_pal;
#ifdef USE_WARM_TINT
uniform vec4 u_weights[NUM_TAPS];
#else
uniform float u_weights;
#endif
#ifdef NEVER_DEFINED_FLAG
uniform vec4 u_deadUniform;
#endif
in vec2 v_uv;
out vec4 o_col;
void main() {
  o_col = u_pal.base * u_weights[0] + u_pal.accent * u_weights[2] + vec4(v_uv, 0.0, 1.0);
}
)";
  CHECK(compileGlslEsToSpirv(ppFs, ShaderStage::Fragment, {}, fsWords, glsl, err));
  CHECK(glsl.find("u_deadUniform") == std::string::npos);
  CHECK(glsl.find("struct Palette") < glsl.find("uniform bgfx_Uniforms"));

  // Dead-only uniform inside #ifdef must not produce an empty bgfx_Uniforms block.
  const std::string deadUniformOnly = R"(#version 310 es
precision highp float;
#ifdef NEVER_DEFINED
uniform vec4 u_never;
#endif
out vec4 o_col;
void main() { o_col = vec4(1.0); }
)";
  CHECK(compileGlslEsToSpirv(deadUniformOnly, ShaderStage::Fragment, {}, fsWords, glsl, err));
  CHECK(glsl.find("bgfx_Uniforms") == std::string::npos);

  // 2. Identifiers containing "main" and struct member named "main" in a vertex shader.
  const std::string mainVs = R"(#version 310 es
precision highp float;
in vec3 a_position;
uniform vec4 u_mainColor;
struct Domain { vec4 main; };
varying vec4 v_mainOut;
vec4 helper_main(vec4 remain) {
  Domain d;
  d.main = remain * u_mainColor;
  return d.main;
}
void main(void) {
  v_mainOut = helper_main(vec4(a_position, 1.0));
  gl_Position = v_mainOut;
}
)";
  const std::string mainFs = R"(#version 310 es
precision highp float;
varying vec4 v_mainOut;
out vec4 o_color;
void main() { o_color = v_mainOut; }
)";
  CHECK(compileGlslEsToSpirv(mainVs, ShaderStage::Vertex, {}, vsWords, glsl, err));
  CHECK(glsl.find("u_mainColor") != std::string::npos);
  CHECK(glsl.find("v_mainOut") != std::string::npos);
  CHECK(glsl.find("helper_main") != std::string::npos);
  CHECK(glsl.find("d.main") != std::string::npos);
  CHECK(glsl.find("void wyvernMain") != std::string::npos);
  CHECK(compileGlslEsToSpirv(mainFs, ShaderStage::Fragment, {}, fsWords, glsl, err));
  {
    Varyings vsOut, fsIn;
    CHECK(readVaryings(vsWords, ShaderStage::Vertex, vsOut));
    CHECK(readVaryings(fsWords, ShaderStage::Fragment, fsIn));
    CHECK(linkVaryings(vsOut, fsIn, vsWords, patched, err));
  }

  // 3. Array, matrix, struct, and comma-separated varyings with location remapping & non-overlap.
  const std::string complexVs = R"(#version 310 es
precision highp float;
in vec3 a_position;
struct Surface {
  vec3 normal;
  vec2 uv;
  mat2 basis;
};
out vec4 v_unusedArr[2];
out mat3 v_tbn;
out vec3 v_samples[3];
out Surface v_surf;
out vec2 v_a, v_b;
void main() {
  v_unusedArr[0] = vec4(1.0);
  v_unusedArr[1] = vec4(2.0);
  v_tbn = mat3(1.0);
  v_samples[0] = a_position;
  v_samples[1] = a_position * 0.5;
  v_samples[2] = a_position * 0.25;
  v_surf.normal = vec3(0.0, 1.0, 0.0);
  v_surf.uv = a_position.xy;
  v_surf.basis = mat2(1.0);
  v_a = a_position.xy;
  v_b = a_position.yz;
  gl_Position = vec4(a_position, 1.0);
}
)";
  // Declare FS inputs in reversed order and omit v_unusedArr to exercise multi-slot remapping.
  const std::string complexFs = R"(#version 310 es
precision highp float;
struct Surface {
  vec3 normal;
  vec2 uv;
  mat2 basis;
};
in vec2 v_b, v_a;
in Surface v_surf;
in vec3 v_samples[3];
in mat3 v_tbn;
out vec4 o_color;
void main() {
  vec3 n = v_tbn * v_surf.normal;
  vec2 p = v_surf.basis * (v_a + v_b + v_surf.uv);
  o_color = vec4(n + v_samples[0] + v_samples[2], p.x);
}
)";
  CHECK(compileGlslEsToSpirv(complexVs, ShaderStage::Vertex, {}, vsWords, glsl, err));
  CHECK(compileGlslEsToSpirv(complexFs, ShaderStage::Fragment, {}, fsWords, glsl, err));
  {
    Varyings vsOut, fsIn, remappedOut;
    CHECK(readVaryings(vsWords, ShaderStage::Vertex, vsOut));
    CHECK(readVaryings(fsWords, ShaderStage::Fragment, fsIn));
    auto findVar = [](const Varyings &list, const char *name) -> const Varying * {
      for (const auto &v : list) if (v.name == name) return &v;
      return nullptr;
    };
    CHECK(findVar(vsOut, "v_unusedArr") && findVar(vsOut, "v_unusedArr")->slots == 2);
    CHECK(findVar(vsOut, "v_tbn") && findVar(vsOut, "v_tbn")->slots == 3);
    CHECK(findVar(vsOut, "v_samples") && findVar(vsOut, "v_samples")->slots == 3);
    CHECK(findVar(vsOut, "v_surf") && findVar(vsOut, "v_surf")->slots == 4);
    CHECK(findVar(vsOut, "v_a") && findVar(vsOut, "v_b"));
    CHECK(linkVaryings(vsOut, fsIn, vsWords, patched, err));
    CHECK(!patched.empty());
    CHECK(readVaryings(patched, ShaderStage::Vertex, remappedOut));
    // Verify no two VS outputs overlap across their [location, location + slots) ranges.
    for (size_t i = 0; i < remappedOut.size(); ++i) {
      for (size_t j = i + 1; j < remappedOut.size(); ++j) {
        const uint32_t a0 = remappedOut[i].location, a1 = a0 + remappedOut[i].slots;
        const uint32_t b0 = remappedOut[j].location, b1 = b0 + remappedOut[j].slots;
        CHECK(!(a0 < b1 && b0 < a1));
      }
    }
    // Verify every FS input matches its VS output exactly after remapping.
    for (const auto &in : fsIn) {
      const Varying *out = findVar(remappedOut, in.name.c_str());
      CHECK(out && out->location == in.location && out->slots == in.slots && out->typeSig == in.typeSig);
    }

    // Mismatched array length or struct layout must be rejected by linkVaryings.
    Varyings badIn = fsIn;
    for (auto &v : badIn) {
      if (v.name == "v_samples") { v.slots = 2; v.typeSig = "a2<v3<f32>>"; }
    }
    CHECK(!linkVaryings(vsOut, badIn, vsWords, patched, err));
  }

  // 4. Interface block varying with distinct VS/FS instance names (`vs_out` vs `fs_in`).
  const std::string blockVs = R"(#version 310 es
precision highp float;
in vec3 a_position;
out vec4 v_extra;
out VS_OUT {
  vec3 normal;
  mat2 rot;
  vec2 taps[2];
} vs_out;
void main() {
  v_extra = vec4(1.0);
  vs_out.normal = a_position;
  vs_out.rot = mat2(1.0);
  vs_out.taps[0] = a_position.xy;
  vs_out.taps[1] = a_position.yz;
  gl_Position = vec4(a_position, 1.0);
}
)";
  const std::string blockFs = R"(#version 310 es
precision highp float;
in VS_OUT {
  vec3 normal;
  mat2 rot;
  vec2 taps[2];
} fs_in;
out vec4 o_color;
void main() {
  vec2 t = fs_in.rot * (fs_in.taps[0] + fs_in.taps[1]);
  o_color = vec4(fs_in.normal, t.x);
}
)";
  CHECK(compileGlslEsToSpirv(blockVs, ShaderStage::Vertex, {}, vsWords, glsl, err));
  CHECK(compileGlslEsToSpirv(blockFs, ShaderStage::Fragment, {}, fsWords, glsl, err));
  {
    Varyings vsOut, fsIn, remappedOut;
    CHECK(readVaryings(vsWords, ShaderStage::Vertex, vsOut));
    CHECK(readVaryings(fsWords, ShaderStage::Fragment, fsIn));
    CHECK(fsIn.size() == 1 && fsIn[0].name == "block:VS_OUT" && fsIn[0].slots == 5);
    CHECK(linkVaryings(vsOut, fsIn, vsWords, patched, err));
    CHECK(!patched.empty());
    CHECK(readVaryings(patched, ShaderStage::Vertex, remappedOut));
    for (size_t i = 0; i < remappedOut.size(); ++i) {
      for (size_t j = i + 1; j < remappedOut.size(); ++j) {
        const uint32_t a0 = remappedOut[i].location, a1 = a0 + remappedOut[i].slots;
        const uint32_t b0 = remappedOut[j].location, b1 = b0 + remappedOut[j].slots;
        CHECK(!(a0 < b1 && b0 < a1));
      }
    }
  }

  std::cout << "[PASS] testCustomPackRewriterAndVaryings\n";
}

}  // namespace

int main() {
  testShaderBlobParseAndErrors();
  testCompileGlslEs310VertexAndFragmentPair();
  testLegacyGlslEs100AndCompute();
  testRenderDragonTranslation();
  testCustomPackRewriterAndVaryings();
  testShaderDiskCache();
  testVulkan11DevicePolicy();
  std::cout << "ALL WYVERN_VK HOST UNIT TESTS PASSED.\n";
  return 0;
}

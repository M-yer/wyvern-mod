#pragma once

#include "shader_blob.h"
#include "shader_cache.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace wyvern::vk {

// Matches pinned upstream bgfx eaab1be0 renderer_vk.cpp ShaderVK::create:
// VS/CS uniform buffer is at set=0, binding=0; FS uniform buffer is at set=0, binding=48.
constexpr uint32_t kBgfxUniformSet = 0;
constexpr uint32_t kBgfxVertexUniformBinding = 0;
constexpr uint32_t kBgfxComputeUniformBinding = 0;
constexpr uint32_t kBgfxFragmentUniformBinding = 48;
constexpr uint32_t kBgfxVertexSamplerBindingBase = 16;
constexpr uint32_t kBgfxFragmentSamplerBindingBase = 64;

struct CompiledShader {
  ShaderStage stage = ShaderStage::Unknown;
  uint64_t blobHash = 0;
  uint32_t uniformBinding = 0;
  std::vector<BgfxUniformDecl> uniforms;
  std::vector<uint16_t> attrIds;
  uint16_t uniformBufferSize = 0;
  std::vector<uint32_t> spirv;
  std::string rewrittenGlsl;  // populated when compiled from GLSL ES (empty on cache hit or precompiled SPIR-V)
  bool usesFragCoord = false;
  bool usesDerivatives = false;
  bool fromCache = false;
  bool wasPrecompiledSpirv = false;
};

// mediump/lowp survive translation (SPIR-V RelaxedPrecision) unless disabled.
// Default ON; WYVERN_RELAXED_PRECISION=0 or setRelaxedPrecisionEnabled(false) restores all-fp32.
bool relaxedPrecisionEnabled();
void setRelaxedPrecisionEnabled(bool on);

// Rewrites a RenderDragon / bgfx GLSL ES shader body into Vulkan-ready GLSL 450
// following bgfx's uniform block conventions (bgfx_Uniforms at set=0, binding=0/48).
std::string rewriteGlslEsForVulkan(const std::string &source,
                                   ShaderStage stage,
                                   const std::vector<BgfxUniformDecl> &uniforms);

// Compiles a raw GLSL ES string (already rewritten or raw) for `stage` directly into SPIR-V 1.3 (Vulkan 1.1).
bool compileGlslEsToSpirv(const std::string &glslSource,
                          ShaderStage stage,
                          const std::vector<BgfxUniformDecl> &uniforms,
                          std::vector<uint32_t> &outSpirv,
                          std::string &outRewrittenGlsl,
                          std::string &errorOut);

// End-to-end M3 shader path:
// bgfx shader blob (VSH/FSH/CSH headers + GLSL ES or SPIR-V body) -> optional disk cache -> glslang -> SPIR-V.
bool compileBgfxShaderBlob(const uint8_t *blobData,
                           size_t blobSize,
                           ShaderDiskCache *cache,
                           CompiledShader &out,
                           std::string &errorOut);

}  // namespace wyvern::vk

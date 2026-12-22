#pragma once

#include <bgfx/renderer_context_i.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace wyvern::vk {

enum class ShaderStage : uint8_t {
  Unknown = 0,
  Vertex,
  Fragment,
  Compute,
};

struct BgfxUniformDecl {
  std::string name;
  uint8_t rawType = 0;       // bgfx::UniformType::Enum | BGFX_UNIFORM_MASK bits
  uint8_t num = 0;           // array count (or sampler/storage slot index)
  uint16_t regIndex = 0;     // register / image binding index
  uint16_t regCount = 0;     // register count / sampler or storage binding index
  uint8_t texComponent = 0;  // v8+
  uint8_t texDimension = 0;  // v8+
  uint16_t texFormat = 0;    // v8+

  bgfx::UniformType::Enum baseType() const {
    return static_cast<bgfx::UniformType::Enum>(rawType & ~BGFX_UNIFORM_MASK);
  }
  bool isSampler() const {
    return (rawType & BGFX_UNIFORM_SAMPLERBIT) != 0 || baseType() == bgfx::UniformType::Sampler;
  }
  bool isStorage() const {
    return baseType() == bgfx::UniformType::End;
  }
};

struct BgfxShaderBlob {
  uint32_t magic = 0;
  ShaderStage stage = ShaderStage::Unknown;
  uint8_t version = 0;
  uint32_t hashIn = 0;
  uint32_t hashOut = 0;
  std::vector<BgfxUniformDecl> uniforms;
  std::vector<uint8_t> code;          // GLSL ES source bytes OR SPIR-V binary bytes
  bool payloadIsSpirv = false;
  std::vector<uint16_t> attrIds;      // optional trailing vertex attribute IDs
  uint16_t uniformBufferSize = 0;     // trailing m_size (bytes)
};

// Parses a RenderDragon / bgfx shader blob (VSH/FSH v5+, CSH v3+, up through v11).
// Returns false with a clear human-readable reason in `errorOut` on malformed input.
bool parseBgfxShaderBlob(const uint8_t *data, size_t size, BgfxShaderBlob &out, std::string &errorOut);

// Builds a valid bgfx shader blob (defaults to VSH\x05 / FSH\x05 / CSH\x03 matching RenderDragon 1.26.70.3).
std::vector<uint8_t> buildBgfxShaderBlob(ShaderStage stage,
                                         uint8_t version,
                                         uint32_t hashIn,
                                         const std::vector<BgfxUniformDecl> &uniforms,
                                         const std::string &glslSource,
                                         const std::vector<uint16_t> &attrIds = {},
                                         uint16_t uniformBufferSize = 0);

const char *shaderStageName(ShaderStage stage);

}  // namespace wyvern::vk

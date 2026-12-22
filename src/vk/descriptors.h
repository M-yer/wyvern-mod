#pragma once
#include "shader_compiler.h"
#include <SPIRV/spirv.hpp>
#include <vulkan/vulkan.h>
#include <algorithm>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <cstring>
#include <string_view>

namespace wyvern::vk {

struct Descriptor {
  VkDescriptorSetLayoutBinding layout{};
  unsigned slot = 0;
  std::string samplerName;
};

// Reflect final words (also on disk-cache hits). GL gives samplers, images and
// SSBOs separate binding namespaces. Assign unique Vulkan bindings before
// creating the module, preserving the original RenderBind slot for each.
struct VertexInput {
  unsigned location, semantic, variable;
  bool integer;
};

inline bool reflectBindings(CompiledShader &shader, std::vector<Descriptor> &out,
                            std::vector<VertexInput> &inputs) {
  std::unordered_map<unsigned, std::string_view> names;
  std::unordered_map<unsigned, unsigned> locations;
  auto &words = shader.spirv;
  if (words.size() < 5 || words[0] != spv::MagicNumber) return false;
  std::unordered_map<unsigned, unsigned> pointers, variables, classes;
  std::unordered_set<unsigned> integerTypes;
  std::unordered_map<unsigned, VkDescriptorType> types;
  std::vector<size_t> bindings;
  std::unordered_map<unsigned, unsigned> constants, arrayLengths;
  std::vector<std::string_view> uniformNames;
  unsigned uniformBlock = 0;
  for (size_t i = 5; i < words.size();) {
    auto *p = words.data() + i;
    unsigned n = p[0] >> 16;
    if (!n || n > words.size() - i) return false;
    switch (p[0] & 0xffff) {
    case spv::OpName: {
      if (n < 3) return false;
      const auto *name = reinterpret_cast<const char *>(p + 2);
      if (!std::memchr(name, 0, (n - 2) * 4)) return false;
      names[p[1]] = name;
      if (!shader.wasPrecompiledSpirv && names[p[1]] == "bgfx_Uniforms") uniformBlock = p[1];
      break;
    }
    case spv::OpMemberName: {
      if (n < 4) return false;
      if (p[1] != uniformBlock) break;
      const auto *name = reinterpret_cast<const char *>(p + 3);
      if (p[2] != uniformNames.size() || !std::memchr(name, 0, (n - 3) * 4)) return false;
      uniformNames.emplace_back(name);
      break;
    }
    case spv::OpConstant:
      if (n == 4) constants[p[2]] = p[3];
      break;
    case spv::OpTypeArray:
      if (n == 4) arrayLengths[p[1]] = constants[p[3]];
      break;
    case spv::OpTypeStruct: {
      if (n < 2) return false;
      if (p[1] != uniformBlock) break;
      // GLES tables contain inactive uniforms and sometimes only the used
      // prefix of an array. Pack in the generated block's actual member order.
      if (uniformNames.size() != n - 2) return false;
      std::vector<BgfxUniformDecl> members;
      for (unsigned j = 0; j < uniformNames.size(); ++j) {
        auto it = std::find_if(shader.uniforms.begin(), shader.uniforms.end(),
                               [&](const auto &u) { return u.name == uniformNames[j]; });
        BgfxUniformDecl member = it == shader.uniforms.end()
            ? BgfxUniformDecl{std::string(uniformNames[j]), bgfx::UniformType::Vec4, 1} : *it;
        auto length = arrayLengths.find(p[j + 2]);
        if (length != arrayLengths.end()) {
          if (!length->second || length->second > 255) return false;
          member.num = length->second;
        }
        members.push_back(std::move(member));
      }
      shader.uniforms = std::move(members);
      break;
    }
    case spv::OpDecorate:
      if (n < 3) return false;
      if (p[2] == spv::DecorationLocation && n == 4) locations[p[1]] = p[3];
      if (p[2] == spv::DecorationBinding) {
        if (n != 4) return false;
        bindings.push_back(i);
      } else if (p[2] == spv::DecorationDescriptorSet && (n != 4 || p[3] != 0))
        return false;
      else if (p[2] == spv::DecorationBufferBlock)
        types[p[1]] = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
      else if (p[2] == spv::DecorationBlock)
        types[p[1]] = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
      break;
    case spv::OpTypeInt:
      if (n != 4) return false;
      integerTypes.insert(p[1]);
      break;
    case spv::OpTypeVector:
      if (n != 4) return false;
      if (integerTypes.count(p[2])) integerTypes.insert(p[1]);
      break;
    case spv::OpTypePointer:
      if (n != 4) return false;
      pointers[p[1]] = p[3];
      break;
    case spv::OpVariable:
      if (n < 4) return false;
      variables[p[2]] = p[1];
      classes[p[2]] = p[3];
      break;
    case spv::OpTypeSampledImage:
      if (n < 3) return false;
      types[p[1]] = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      break;
    case spv::OpTypeImage:
      if (n < 9) return false;
      if (p[7] == 2) types[p[1]] = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
      break;
    }
    i += n;
  }
  if (shader.stage == ShaderStage::Vertex) {
    constexpr std::string_view attrs[] = {
        "a_position",  "a_normal",    "a_tangent",   "a_bitangent", "a_color0",    "a_color1",
        "a_color2",    "a_color3",    "a_indices",   "a_weight",    "a_texcoord0", "a_texcoord1",
        "a_texcoord2", "a_texcoord3", "a_texcoord4", "a_texcoord5", "a_texcoord6", "a_texcoord7",
        "a_texcoord8", "i_data0",     "i_data1",     "i_data2",     "i_data3",     "i_data4"};
    for (auto [id, loc] : locations) {
      if (classes[id] != spv::StorageClassInput) continue;
      unsigned semantic = loc;
      for (unsigned i = 0; i < std::size(attrs); ++i)
        if (attrs[i] == names[id]) semantic = i;
      inputs.push_back({loc, semantic, id, integerTypes.count(pointers[variables[id]]) != 0});
    }
  }
  const bool fragment = shader.stage == ShaderStage::Fragment;
  const auto stage = fragment                               ? VK_SHADER_STAGE_FRAGMENT_BIT
                     : shader.stage == ShaderStage::Compute ? VK_SHADER_STAGE_COMPUTE_BIT
                                                            : VK_SHADER_STAGE_VERTEX_BIT;
  if (bindings.size() > 128) return false;
  for (auto i : bindings) {
    auto id = words[i + 1];
    auto it = types.find(pointers[variables[id]]);
    if (it == types.end()) return false;
    auto type = classes[id] == spv::StorageClassStorageBuffer ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : it->second;
    unsigned slot = words[i + 3];
    unsigned base = fragment ? kBgfxFragmentSamplerBindingBase : kBgfxVertexSamplerBindingBase;
    if (type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER && slot >= base) slot -= base;
    if (type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && slot >= 64) return false;
    unsigned binding = words[i + 3] = (fragment ? 128u : 0u) + out.size();
    out.push_back({{binding, type, 1, stage, nullptr}, slot, {}});
    if (type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER && !shader.wasPrecompiledSpirv)
      out.back().samplerName = names[id];
  }
  return true;
}
} // namespace wyvern::vk

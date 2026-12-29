#include "shader_interface.h"
#ifdef WYVERN_CHECK_DESCRIPTORS
#include "descriptors.h"
#endif
#include <fstream>
#include <iostream>

using namespace wyvern::vk;

int main(int argc, char **argv) {
  if (argc != 2) {
    std::cerr << "usage: wyvern_shader_corpus <tools/shaderdump output>\n";
    return 2;
  }
  std::ifstream file(argv[1], std::ios::binary);
  unsigned long relaxedDecos = 0;
  unsigned total = 0, compiled = 0, programs = 0, linked = 0, remapped = 0;
  CompiledShader vertex;
  std::string name;
  for (;;) {
    size_t size = 0;
    if (!(file >> size) || size > (64u << 20) || file.get() != ' ' || !std::getline(file, name)) {
      std::cerr << "Missing or malformed corpus record after " << name << "\n";
      return 2;
    }
    if (!size) {
      if (!total || name != std::to_string(total) || file.peek() != EOF) {
        std::cerr << "Invalid corpus count or trailer\n";
        return 2;
      }
      break;
    }
    std::vector<uint8_t> data(size);
    if (!file.read(reinterpret_cast<char *>(data.data()), size)) {
      std::cerr << "Short read: " << name << "\n";
      return 2;
    }
    ++total;
    if (data[0] == 'V') vertex = {};
    if (data[0] == 'F') ++programs;
    CompiledShader shader;
    std::string error;
    if (!compileBgfxShaderBlob(data.data(), size, nullptr, shader, error) || shader.wasPrecompiledSpirv) {
      std::cerr << name << ": " << error << "\n";
      continue;
    }
#ifdef WYVERN_CHECK_DESCRIPTORS
    std::vector<Descriptor> descriptors;
    std::vector<VertexInput> inputs;
    if (!reflectBindings(shader, descriptors, inputs)) {
      std::cerr << name << ": descriptor reflection failed\n";
      continue;
    }
#endif
    ++compiled;
    for (size_t i = 5; i + 2 < shader.spirv.size(); i += shader.spirv[i] >> 16 ? shader.spirv[i] >> 16 : 1)
      if ((shader.spirv[i] & 0xffff) == 71 && shader.spirv[i + 2] == 0) ++relaxedDecos;  // OpDecorate RelaxedPrecision
    if (shader.stage == ShaderStage::Vertex) vertex = std::move(shader);
    if (shader.stage == ShaderStage::Fragment) {
      // Native clears share the preceding vertex shader.
      if (vertex.spirv.empty()) {
        std::cerr << name << ": no compiled vertex shader\n";
        continue;
      }
      Varyings outputs, inputs;
      std::vector<uint32_t> patched;
      if (!readVaryings(vertex.spirv, vertex.stage, outputs) ||
          !readVaryings(shader.spirv, shader.stage, inputs) ||
          !linkVaryings(outputs, inputs, vertex.spirv, patched, error)) {
        std::cerr << name << ": invalid interface " << error << "\n";
        continue;
      }
      if (!patched.empty()) {
        ++remapped;
        if (!readVaryings(patched, vertex.stage, outputs)) {
          std::cerr << name << ": bad remapped vertex module\n";
          continue;
        }
      }
      bool valid = true;
      for (size_t a = 0; a < outputs.size(); ++a) {
        for (size_t b = a + 1; b < outputs.size(); ++b) {
          const uint32_t a0 = outputs[a].location, a1 = a0 + outputs[a].slots;
          const uint32_t b0 = outputs[b].location, b1 = b0 + outputs[b].slots;
          if (a0 < b1 && b0 < a1) valid = false;
        }
      }
      for (const auto &in : inputs) {
        unsigned matches = 0;
        for (const auto &out : outputs) {
          if (in.location != out.location) continue;
          ++matches;
          valid &= out.name == in.name && out.type == in.type &&
                   out.typeSig == in.typeSig && out.slots == in.slots;
        }
        valid &= matches == 1;
      }
      if (!valid) {
        std::cerr << name << ": compiled varying locations disagree\n";
        continue;
      }
      ++linked;
    }
  }
  std::cout << "Compiled " << compiled << "/" << total << " shaders, matched " << linked << "/"
            << programs << " graphics interfaces (" << remapped << " remapped), RelaxedPrecision decorations " << relaxedDecos << "\n";
  return (compiled == total && linked == programs) ? 0 : 1;
}

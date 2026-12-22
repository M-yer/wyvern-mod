#pragma once

#include "shader_compiler.h"
#include <SPIRV/spirv.hpp>
#include <algorithm>
#include <cstring>
#include <unordered_map>

namespace wyvern::vk {

struct Varying {
  std::string name;
  uint32_t location, type;
  size_t locationWord;
};
using Varyings = std::vector<Varying>;

// Read the scalar/vector varyings emitted by RenderDragon, including cache hits.
// The IDs in two modules are unrelated, so compare scalar kind, width and lanes.
inline bool readVaryings(const std::vector<uint32_t> &words, ShaderStage stage, Varyings &out) {
  out.clear();
  const auto storage = stage == ShaderStage::Vertex ? spv::StorageClassOutput : spv::StorageClassInput;
  std::unordered_map<unsigned, std::string> names;
  std::unordered_map<unsigned, unsigned> types;
  std::unordered_map<unsigned, size_t> locations;
  if (words.size() < 5 || words[0] != spv::MagicNumber) return false;
  for (size_t i = 5; i < words.size();) {
    const auto *p = words.data() + i;
    unsigned n = p[0] >> 16;
    if (!n || n > words.size() - i) return false;
    switch (p[0] & 0xffff) {
    case spv::OpName: {
      if (n < 3) return false;
      auto name = reinterpret_cast<const char *>(p + 2);
      if (!std::memchr(name, 0, (n - 2) * 4)) return false;
      names[p[1]] = name;
      break;
    }
    case spv::OpDecorate:
      if (n == 4 && p[2] == spv::DecorationLocation) locations[p[1]] = i + 3;
      break;
    case spv::OpTypeFloat:
      if (n == 3) types[p[1]] = (p[2] << 8) | 1;
      break;
    case spv::OpTypeInt:
      if (n == 4) types[p[1]] = (p[2] << 8) | (2 + p[3]);
      break;
    case spv::OpTypeVector:
      if (n == 4) types[p[1]] = types[p[2]] | (p[3] << 16);
      break;
    case spv::OpTypePointer:
      if (n == 4 && p[2] == storage) types[p[1]] = types[p[3]];
      break;
    case spv::OpVariable:
      if (n >= 4 && p[3] == storage && locations.count(p[2])) {
        auto index = locations.at(p[2]);
        if (names[p[2]].empty() || !types[p[1]]) return false;
        out.push_back({names[p[2]], words[index], types[p[1]], index});
      }
      break;
    case spv::OpFunction:
      return true;
    }
    i += n;
  }
  return false;
}

// GL links by name and can eliminate unused inputs. Keep shared modules
// immutable. Only copy the (smaller) vertex module for mismatched pairs.
inline bool linkVaryings(const Varyings &outputs, const Varyings &inputs,
                         const std::vector<uint32_t> &vertex, std::vector<uint32_t> &patched,
                         std::string &error) {
  patched.clear();
  for (const auto &in : inputs) {
    auto v = std::find_if(outputs.begin(), outputs.end(), [&](const auto &o) { return o.name == in.name; });
    if (v == outputs.end() || v->type != in.type) {
      error = "missing or incompatible vertex output for " + in.name;
      return false;
    }
    if (v->location != in.location) {
      if (patched.empty()) patched = vertex;
      patched[v->locationWord] = in.location;
    }
  }
  if (patched.empty()) return true;
  unsigned spare = 0;
  for (const auto &out : outputs) {
    if (std::any_of(inputs.begin(), inputs.end(), [&](const auto &i) { return i.name == out.name; })) continue;
    while (std::any_of(inputs.begin(), inputs.end(), [&](const auto &i) { return i.location == spare; })) ++spare;
    patched[out.locationWord] = spare++;
  }
  return true;
}

// Unsupported *SCALED formats must be fetched through a matching integer
// input. Convert at the load, preserving the float result ID and its users.
// Work on one pipeline's linked words, never the shared or cached shader.
inline bool convertScaledInputs(std::vector<uint32_t> &words,
                                std::unordered_map<unsigned, bool> signedInputs) {
  if (words.size() < 5 || words[0] != spv::MagicNumber) return false;
  // Reuse existing integer types. SPIR-V forbids duplicate scalar/vector types.
  unsigned integers[2][5]{};
  std::unordered_map<unsigned, unsigned> lanes, pointee, inputPointer;
  size_t functions = 5;
  for (; functions < words.size();) {
    auto p = words.data() + functions;
    unsigned n = p[0] >> 16, op = p[0] & 0xffff;
    if (!n || n > words.size() - functions) return false;
    if (op == spv::OpFunction) break;
    if (op == spv::OpTypeInt && n == 4 && p[2] == 32 && p[3] <= 1)
      integers[p[3]][1] = p[1];
    if (op == spv::OpTypeFloat && n == 3 && p[2] == 32) lanes[p[1]] = 1;
    if (op == spv::OpTypeVector && n == 4 && p[3] >= 2 && p[3] <= 4) {
      if (lanes.count(p[2])) lanes[p[1]] = p[3];
      for (auto &types : integers)
        if (types[1] == p[2]) types[p[3]] = p[1];
    }
    if (op == spv::OpTypePointer && n == 4 && p[2] == spv::StorageClassInput) {
      pointee[p[1]] = p[3];
      inputPointer[p[3]] = p[1];
    }
    functions += n;
  }
  if (functions == words.size()) return false;

  std::vector<uint32_t> globals, declarations, code;
  auto &next = words[3];
  auto integerType = [&](bool sign, unsigned width) {
    auto &types = integers[sign];
    if (!types[1]) {
      types[1] = next++;
      declarations.insert(declarations.end(), {4u << 16 | spv::OpTypeInt, types[1], 32, unsigned(sign)});
    }
    if (!types[width]) {
      types[width] = next++;
      declarations.insert(declarations.end(), {4u << 16 | spv::OpTypeVector, types[width], types[1], width});
    }
    return types[width];
  };
  for (size_t i = 5; i < words.size();) {
    auto p = words.data() + i;
    unsigned n = p[0] >> 16, op = p[0] & 0xffff;
    if (!n || n > words.size() - i) return false;
    auto &out = i < functions ? globals : code;
    if ((op == spv::OpVariable && n >= 4 && signedInputs.count(p[2])) ||
        ((op == spv::OpAccessChain || op == spv::OpInBoundsAccessChain) && n >= 5 && signedInputs.count(p[3]))) {
      bool sign = op == spv::OpVariable ? signedInputs.at(p[2]) : signedInputs.at(p[3]);
      unsigned width = lanes[pointee[p[1]]];
      if (!width) return false;
      auto type = integerType(sign, width);
      auto &ptr = inputPointer[type];
      if (!ptr) {
        ptr = next++;
        declarations.insert(declarations.end(), {4u << 16 | spv::OpTypePointer, ptr, spv::StorageClassInput, type});
      }
      signedInputs[p[2]] = sign;
      p[1] = ptr;
      if (op == spv::OpVariable) {
        // Move below existing integer types, which can follow the original variable.
        code.insert(code.end(), p, p + n);
        i += n;
        continue;
      }
    } else if (op == spv::OpLoad && n >= 4 && signedInputs.count(p[3])) {
      const bool sign = signedInputs.at(p[3]);
      const unsigned width = lanes[p[1]];
      if (!width) return false;
      const unsigned value = next++, type = integerType(sign, width);
      code.insert(code.end(), {p[0], type, value});
      code.insert(code.end(), p + 3, p + n);
      auto convert = sign ? spv::OpConvertSToF : spv::OpConvertUToF;
      code.insert(code.end(), {4u << 16 | convert, p[1], p[2], value});
      i += n;
      continue;
    }
    out.insert(out.end(), p, p + n);
    i += n;
  }
  words.resize(5);
  words.insert(words.end(), globals.begin(), globals.end());
  words.insert(words.end(), declarations.begin(), declarations.end());
  words.insert(words.end(), code.begin(), code.end());
  return true;
}

} // namespace wyvern::vk

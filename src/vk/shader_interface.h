#pragma once

#include "shader_compiler.h"
#include <SPIRV/spirv.hpp>
#include <algorithm>
#include <cstring>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace wyvern::vk {

struct Varying {
  std::string name;
  uint32_t location = 0, type = 0;
  size_t locationWord = 0;
  uint32_t slots = 1;
  std::string typeSig;
};
using Varyings = std::vector<Varying>;

inline uint32_t hashVaryingTypeSig(const std::string &sig) {
  uint32_t h = 2166136261u;
  for (unsigned char c : sig) {
    h ^= c;
    h *= 16777619u;
  }
  return h ? h : 1u;
}

// Read scalar, vector, matrix, array, and struct varyings (including cache hits).
// SPIR-V IDs in two modules are unrelated, so compare canonical structural type signatures
// and track multi-location slot counts for matrices, arrays, and structs.
inline bool readVaryings(const std::vector<uint32_t> &words, ShaderStage stage, Varyings &out) {
  out.clear();
  const auto storage = stage == ShaderStage::Vertex ? spv::StorageClassOutput : spv::StorageClassInput;
  struct TypeInfo {
    uint32_t code = 0;
    uint32_t slots = 0;
    std::string sig;
    unsigned blockStruct = 0;
  };
  std::unordered_map<unsigned, std::string> names;
  std::unordered_map<unsigned, TypeInfo> types;
  std::unordered_map<unsigned, size_t> locations;
  std::unordered_set<unsigned> blockStructs;
  std::unordered_map<unsigned, uint32_t> constants;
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
      else if (n >= 3 && p[2] == spv::DecorationBlock) blockStructs.insert(p[1]);
      break;
    case spv::OpConstant:
      if (n == 4) constants[p[2]] = p[3];
      break;
    case spv::OpTypeBool:
      if (n == 2) {
        std::string sig = "b";
        types[p[1]] = {hashVaryingTypeSig(sig), 1, std::move(sig), 0};
      }
      break;
    case spv::OpTypeFloat:
      if (n == 3) {
        types[p[1]] = {(p[2] << 8) | 1u, 1, "f" + std::to_string(p[2]), 0};
      }
      break;
    case spv::OpTypeInt:
      if (n == 4) {
        types[p[1]] = {(p[2] << 8) | (2u + p[3]), 1, (p[3] ? "i" : "u") + std::to_string(p[2]), 0};
      }
      break;
    case spv::OpTypeVector:
      if (n == 4) {
        auto it = types.find(p[2]);
        if (it != types.end() && it->second.slots > 0) {
          const uint32_t count = p[3];
          const bool wide64 = (it->second.sig == "f64" || it->second.sig == "i64" || it->second.sig == "u64");
          const uint32_t slots = (wide64 && count >= 3) ? 2u : 1u;
          types[p[1]] = {it->second.code | (count << 16), slots,
                         "v" + std::to_string(count) + "<" + it->second.sig + ">", 0};
        }
      }
      break;
    case spv::OpTypeMatrix:
      if (n == 4) {
        auto it = types.find(p[2]);
        if (it != types.end() && it->second.slots > 0 && p[3] > 0) {
          std::string sig = "m" + std::to_string(p[3]) + "<" + it->second.sig + ">";
          types[p[1]] = {hashVaryingTypeSig(sig), it->second.slots * p[3], std::move(sig), 0};
        }
      }
      break;
    case spv::OpTypeArray:
      if (n == 4) {
        auto elem = types.find(p[2]);
        auto len = constants.find(p[3]);
        if (elem != types.end() && elem->second.slots > 0 && len != constants.end() && len->second > 0) {
          std::string sig = "a" + std::to_string(len->second) + "<" + elem->second.sig + ">";
          types[p[1]] = {hashVaryingTypeSig(sig), elem->second.slots * len->second, std::move(sig),
                         elem->second.blockStruct};
        }
      }
      break;
    case spv::OpTypeStruct:
      if (n >= 2) {
        bool allKnown = (n > 2);
        uint32_t totalSlots = 0;
        std::string sig = "s{";
        for (unsigned j = 2; j < n; ++j) {
          auto it = types.find(p[j]);
          if (it == types.end() || it->second.slots == 0) {
            allKnown = false;
            break;
          }
          if (j > 2) sig += ",";
          sig += it->second.sig;
          totalSlots += it->second.slots;
        }
        if (allKnown && totalSlots > 0) {
          sig += "}";
          const unsigned blk = blockStructs.count(p[1]) ? p[1] : 0;
          types[p[1]] = {hashVaryingTypeSig(sig), totalSlots, std::move(sig), blk};
        }
      }
      break;
    case spv::OpTypePointer:
      if (n == 4 && p[2] == storage) {
        auto it = types.find(p[3]);
        if (it != types.end()) types[p[1]] = it->second;
      }
      break;
    case spv::OpVariable:
      if (n >= 4 && p[3] == storage && locations.count(p[2])) {
        auto index = locations.at(p[2]);
        auto tit = types.find(p[1]);
        if (tit == types.end() || tit->second.slots == 0) return false;
        std::string varName;
        if (tit->second.blockStruct && !names[tit->second.blockStruct].empty()) {
          // GLSL interface blocks link across stages by block name, not instance name.
          varName = "block:" + names[tit->second.blockStruct];
        } else {
          varName = names[p[2]];
        }
        if (varName.empty()) return false;
        out.push_back({std::move(varName), words[index], tit->second.code, index,
                       tit->second.slots, tit->second.sig});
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
    if (v == outputs.end() || v->type != in.type || v->typeSig != in.typeSig || v->slots != in.slots) {
      error = "missing or incompatible vertex output for " + in.name;
      return false;
    }
    if (v->location != in.location) {
      if (patched.empty()) patched = vertex;
      patched[v->locationWord] = in.location;
    }
  }
  if (patched.empty()) return true;
  std::set<uint32_t> occupied;
  for (const auto &in : inputs) {
    const uint32_t count = std::max(1u, in.slots);
    for (uint32_t k = 0; k < count; ++k) occupied.insert(in.location + k);
  }
  for (const auto &out : outputs) {
    if (std::any_of(inputs.begin(), inputs.end(), [&](const auto &i) { return i.name == out.name; })) continue;
    const uint32_t count = std::max(1u, out.slots);
    uint32_t spare = 0;
    for (;;) {
      bool freeRange = true;
      for (uint32_t k = 0; k < count; ++k) {
        if (occupied.count(spare + k)) {
          freeRange = false;
          spare += k + 1;
          break;
        }
      }
      if (freeRange) break;
    }
    for (uint32_t k = 0; k < count; ++k) occupied.insert(spare + k);
    patched[out.locationWord] = spare;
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

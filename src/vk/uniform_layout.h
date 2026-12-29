#pragma once
// Reads the std140 uniform block layout (member names, Offset, ArrayStride,
// MatrixStride, RowMajor, array lengths) straight from SPIR-V so uniform data
// is packed where the shader actually reads it, for translated and precompiled
// shaders alike. No Vulkan dependency: usable from host tests.
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace wyvern::vk {

struct UniformMember {
  std::string name;
  uint32_t offset = 0, arrayStride = 0, matStride = 0;
  uint32_t arrayLen = 1;  // 1 when not an array
  uint32_t cols = 0;      // >0: matrix
  uint32_t rows = 1;      // vector components (or matrix column length)
  bool rowMajor = false;
};

struct UniformBlockLayout {
  std::vector<UniformMember> members;
  uint32_t size = 0;
};

inline bool parseUniformBlock(const std::vector<uint32_t> &w, UniformBlockLayout &out) {
  enum { OpName = 5, OpMemberName = 6, OpTypeBool = 20, OpTypeInt = 21, OpTypeFloat = 22, OpTypeVector = 23, OpTypeMatrix = 24,
         OpTypeArray = 28, OpTypeStruct = 30, OpTypePointer = 32, OpConstant = 43,
         OpVariable = 59, OpDecorate = 71, OpMemberDecorate = 72 };
  enum { DRowMajor = 4, DColMajor = 5,  // SPIR-V spec Decoration values
         DArrayStride = 6, DMatrixStride = 7, DBlock = 2, DOffset = 35,
         ClassUniform = 2 };
  if (w.size() < 5 || w[0] != 0x07230203u) return false;
  struct Ty { unsigned op = 0, a = 0, b = 0; };  // vec/mat: a=component/column type, b=count; array: a=elem, b=length id
  std::unordered_map<unsigned, Ty> types;
  std::unordered_map<unsigned, unsigned> constants, arrayStride, pointee, uniformVars;
  std::unordered_map<unsigned, std::string> names;
  std::unordered_map<unsigned, std::vector<unsigned>> structs;
  std::unordered_map<uint64_t, std::string> memberNames;
  std::unordered_map<uint64_t, unsigned> offsets, matStrides;
  std::unordered_map<uint64_t, bool> rowMajor;
  std::vector<unsigned> blocks;
  auto key = [](unsigned id, unsigned m) { return (uint64_t(id) << 32) | m; };
  for (size_t i = 5; i < w.size();) {
    const uint32_t *p = w.data() + i;
    unsigned n = p[0] >> 16;
    if (!n || n > w.size() - i) return false;
    switch (p[0] & 0xffff) {
    case OpName:
      if (n >= 3) names[p[1]] = reinterpret_cast<const char *>(p + 2);
      break;
    case OpMemberName:
      if (n >= 4) memberNames[key(p[1], p[2])] = reinterpret_cast<const char *>(p + 3);
      break;
    case OpTypeBool: types[p[1]] = {OpTypeBool, 0, 0}; break;
    case OpTypeInt: types[p[1]] = {OpTypeInt, 0, 0}; break;
    case OpTypeFloat: types[p[1]] = {OpTypeFloat, 0, 0}; break;
    case OpTypeVector: if (n == 4) types[p[1]] = {OpTypeVector, p[2], p[3]}; break;
    case OpTypeMatrix: if (n == 4) types[p[1]] = {OpTypeMatrix, p[2], p[3]}; break;
    case OpTypeArray: if (n == 4) types[p[1]] = {OpTypeArray, p[2], p[3]}; break;
    case OpTypeStruct: structs[p[1]].assign(p + 2, p + n); break;
    case OpTypePointer: if (n == 4 && p[2] == ClassUniform) pointee[p[1]] = p[3]; break;
    case OpConstant: if (n == 4) constants[p[2]] = p[3]; break;
    case OpVariable:
      if (n >= 4 && p[3] == ClassUniform) uniformVars[p[2]] = p[1];
      break;
    case OpDecorate:
      if (n >= 3 && p[2] == DBlock) blocks.push_back(p[1]);
      if (n == 4 && p[2] == DArrayStride) arrayStride[p[1]] = p[3];
      break;
    case OpMemberDecorate:
      if (n >= 4) {
        if (p[3] == DOffset && n == 5) offsets[key(p[1], p[2])] = p[4];
        else if (p[3] == DMatrixStride && n == 5) matStrides[key(p[1], p[2])] = p[4];
        else if (p[3] == DRowMajor) rowMajor[key(p[1], p[2])] = true;
        else if (p[3] == DColMajor) rowMajor[key(p[1], p[2])] = false;
      }
      break;
    }
    i += n;
  }
  // The block bound to a Uniform-class variable; prefer bgfx's own name.
  unsigned block = 0;
  for (auto &[var, ptr] : uniformVars) {
    auto pt = pointee.find(ptr);
    if (pt == pointee.end() || !structs.count(pt->second) ||
        std::find(blocks.begin(), blocks.end(), pt->second) == blocks.end()) continue;
    if (!block || names[pt->second] == "bgfx_Uniforms" || (names[block] != "bgfx_Uniforms" && pt->second < block))
      block = pt->second;
  }
  if (!block) return false;
  out = {};
  const auto &mem = structs[block];
  for (unsigned m = 0; m < mem.size(); ++m) {
    UniformMember u;
    u.name = memberNames[key(block, m)];
    auto off = offsets.find(key(block, m));
    if (off == offsets.end()) return false;
    u.offset = off->second;
    unsigned t = mem[m];
    auto ty = types.find(t);
    if (ty != types.end() && ty->second.op == OpTypeArray) {
      u.arrayLen = std::max(1u, constants[ty->second.b]);
      u.arrayStride = arrayStride[t];
      t = ty->second.a;
      ty = types.find(t);
    }
    if (ty == types.end()) return false;
    if (ty->second.op == OpTypeMatrix) {
      u.cols = ty->second.b;
      auto col = types.find(ty->second.a);
      u.rows = col != types.end() ? col->second.b : 4;
      u.matStride = matStrides.count(key(block, m)) ? matStrides[key(block, m)] : 16;
      u.rowMajor = rowMajor[key(block, m)];
    } else if (ty->second.op == OpTypeVector) {
      u.rows = ty->second.b;
    }
    const uint32_t elem = u.cols ? (u.rowMajor ? u.rows : u.cols) * u.matStride : u.rows * 4;
    const uint32_t stride = u.arrayStride ? u.arrayStride : elem;
    out.size = std::max(out.size, u.offset + (u.arrayLen - 1) * stride + elem);
    out.members.push_back(std::move(u));
  }
  out.size = (out.size + 15u) & ~15u;
  return true;
}

// src is the CPU-side bgfx uniform data: srcElemFloats floats per array element
// (Mat4 16, Mat3 9, Vec4 4), matrices column-major and densely packed.
inline void packUniformMember(const UniformMember &u, const float *src, size_t srcFloats,
                              unsigned srcElemFloats, unsigned srcRows,
                              uint8_t *dst, uint32_t cap) {
  if (!src || srcFloats == 0 || u.offset >= cap) return;
  if (!u.cols) {
    const unsigned rows = std::min(u.rows, srcElemFloats);
    if (!rows) return;
    const uint32_t stride = u.arrayStride ? u.arrayStride : u.rows * 4u;
    if (u.arrayLen == 1 || (stride == srcElemFloats * 4u && rows == srcElemFloats)) {
      const size_t nFloats = std::min<size_t>(size_t(u.arrayLen) * rows, srcFloats);
      const size_t copyFloats = std::min<size_t>(nFloats, (cap - u.offset) / 4u);
      if (copyFloats) std::memcpy(dst + u.offset, src, copyFloats * 4u);
      return;
    }
    for (unsigned e = 0; e < u.arrayLen; ++e) {
      const size_t si = size_t(e) * srcElemFloats;
      const uint32_t di = u.offset + e * stride;
      if (si >= srcFloats || di + 4u > cap) break;
      const size_t copyFloats = std::min<size_t>({size_t(rows), srcFloats - si, size_t((cap - di) / 4u)});
      if (copyFloats) std::memcpy(dst + di, src + si, copyFloats * 4u);
    }
    return;
  }

  if (srcElemFloats < u.cols * srcRows) srcElemFloats = u.cols * srcRows;
  const unsigned copyRows = std::min(u.rows, srcRows);
  if (!copyRows) return;
  const uint32_t elem = (u.rowMajor ? u.rows : u.cols) * u.matStride;
  const uint32_t stride = u.arrayStride ? u.arrayStride : elem;
  if (!u.rowMajor) {
    if (copyRows == srcRows && u.matStride == srcRows * 4u &&
        (u.arrayLen == 1 || (stride == srcElemFloats * 4u && u.cols * srcRows == srcElemFloats))) {
      const size_t nFloats = std::min<size_t>(size_t(u.arrayLen) * u.cols * copyRows, srcFloats);
      const size_t copyFloats = std::min<size_t>(nFloats, (cap - u.offset) / 4u);
      if (copyFloats) std::memcpy(dst + u.offset, src, copyFloats * 4u);
      return;
    }
    for (unsigned e = 0; e < u.arrayLen; ++e) {
      const size_t eSrc = size_t(e) * srcElemFloats;
      const uint32_t eDst = u.offset + e * stride;
      if (eSrc >= srcFloats || eDst + 4u > cap) break;
      for (unsigned c = 0; c < u.cols; ++c) {
        const size_t si = eSrc + size_t(c) * srcRows;
        const uint32_t di = eDst + c * u.matStride;
        if (si >= srcFloats || di + 4u > cap) continue;
        const size_t copyFloats = std::min<size_t>({size_t(copyRows), srcFloats - si, size_t((cap - di) / 4u)});
        if (copyFloats) std::memcpy(dst + di, src + si, copyFloats * 4u);
      }
    }
    return;
  }

  for (unsigned e = 0; e < u.arrayLen; ++e)
    for (unsigned c = 0; c < u.cols; ++c)
      for (unsigned r = 0; r < copyRows; ++r) {
        const size_t si = size_t(e) * srcElemFloats + size_t(c) * srcRows + r;
        const uint32_t di = u.offset + e * stride + r * u.matStride + c * 4;
        if (si >= srcFloats || di + 4 > cap) continue;
        std::memcpy(dst + di, src + si, 4);
      }
}

}  // namespace wyvern::vk

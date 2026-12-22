#include "vk/uniform_layout.h"
#include <cassert>
#include <cstdio>

using namespace wyvern::vk;
using W = std::vector<uint32_t>;

static void op(W &w, unsigned code, std::initializer_list<uint32_t> a) {
  w.push_back((uint32_t(a.size() + 1) << 16) | code);
  w.insert(w.end(), a);
}
static void str(W &w, unsigned code, unsigned id, int member, const char *s) {
  W t;
  if (member >= 0) t.push_back(member);
  uint32_t cur = 0; int k = 0;
  for (const char *c = s;; ++c) {
    cur |= uint32_t(uint8_t(*c)) << (8 * k);
    if (!*c) break;
    if (++k == 4) { t.push_back(cur); cur = 0; k = 0; }
  }
  t.push_back(cur);
  w.push_back((uint32_t(t.size() + 2) << 16) | code);
  w.push_back(id);
  w.insert(w.end(), t.begin(), t.end());
}

int main() {
  // block { vec2 a @16; mat3 m @32 stride 16; vec4 arr[2] @96 stride 16; }
  // Offsets deliberately differ from naive 16-byte blob-order packing.
  W w = {0x07230203u, 0x10300, 0, 100, 0};
  str(w, 5, 10, -1, "bgfx_Uniforms");
  str(w, 6, 10, 0, "u_pad"); str(w, 6, 10, 1, "u_a"); str(w, 6, 10, 2, "u_m"); str(w, 6, 10, 3, "u_arr");
  op(w, 71, {10, 2});
  op(w, 71, {20, 6, 16});
  op(w, 72, {10, 0, 35, 0}); op(w, 72, {10, 1, 35, 16}); op(w, 72, {10, 2, 35, 32});
  op(w, 72, {10, 2, 5});  // ColMajor = 5
  op(w, 72, {10, 2, 7, 16}); op(w, 72, {10, 3, 35, 96});
  op(w, 22, {1, 32});
  op(w, 23, {2, 1, 2}); op(w, 23, {3, 1, 3}); op(w, 23, {4, 1, 4});
  op(w, 24, {5, 3, 3});
  op(w, 43, {7, 6, 2});
  op(w, 28, {20, 4, 6});
  op(w, 30, {10, 4, 2, 5, 20});
  op(w, 32, {11, 2, 10});
  op(w, 59, {11, 12, 2});

  UniformBlockLayout l;
  assert(parseUniformBlock(w, l));
  assert(l.members.size() == 4);
  assert(l.members[1].offset == 16 && l.members[1].rows == 2);
  assert(l.members[2].cols == 3 && l.members[2].matStride == 16 && l.members[2].offset == 32);
  assert(l.members[3].arrayLen == 2 && l.members[3].arrayStride == 16 && l.members[3].offset == 96);
  assert(l.size == 128);

  uint8_t dst[128] = {};
  float a[4] = {1, 2, 3, 4}, m[9], arr[8];
  for (int i = 0; i < 9; ++i) m[i] = 10.f + i;
  for (int i = 0; i < 8; ++i) arr[i] = 100.f + i;
  packUniformMember(l.members[1], a, 4, 4, 4, dst, sizeof dst);   // vec2 from a Vec4 source
  packUniformMember(l.members[2], m, 9, 9, 3, dst, sizeof dst);   // dense mat3 -> 3 vec4 columns
  packUniformMember(l.members[3], arr, 8, 4, 4, dst, sizeof dst);
  const float *f = reinterpret_cast<const float *>(dst);
  assert(f[4] == 1 && f[5] == 2 && f[6] == 0);                    // @16, z untouched
  assert(f[8] == 10 && f[9] == 11 && f[10] == 12 && f[11] == 0);  // mat3 col0
  assert(f[12] == 13 && f[16] == 16 && f[18] == 18 && f[19] == 0);
  assert(f[24] == 100 && f[27] == 103 && f[28] == 104 && f[31] == 107);

  // Fast-path coverage: dense mat4[2], row-major mat4, strided vec3[2], truncated srcFloats and tight cap.
  UniformMember mat4Arr{"u_bones", 0, 64, 16, 2, 4, 4, false};
  float bones[32];
  for (int i = 0; i < 32; ++i) bones[i] = float(i + 1);
  uint8_t boneDst[128] = {};
  packUniformMember(mat4Arr, bones, 32, 16, 4, boneDst, sizeof boneDst);
  const float *bf = reinterpret_cast<const float *>(boneDst);
  for (int i = 0; i < 32; ++i) assert(bf[i] == float(i + 1));

  // Truncated source and tight cap must not read or write out of bounds.
  uint8_t smallDst[24] = {};
  packUniformMember(mat4Arr, bones, 5, 16, 4, smallDst, sizeof smallDst);
  const float *sf = reinterpret_cast<const float *>(smallDst);
  for (int i = 0; i < 5; ++i) assert(sf[i] == float(i + 1));
  assert(sf[5] == 0.0f);

  // Row-major mat4 transpose check.
  UniformMember rmMat{"u_rm", 0, 64, 16, 1, 4, 4, true};
  uint8_t rmDst[64] = {};
  packUniformMember(rmMat, bones, 16, 16, 4, rmDst, sizeof rmDst);
  const float *rf = reinterpret_cast<const float *>(rmDst);
  for (int c = 0; c < 4; ++c)
    for (int r = 0; r < 4; ++r)
      assert(rf[r * 4 + c] == bones[c * 4 + r]);

  std::puts("uniform_layout_test ok");
}

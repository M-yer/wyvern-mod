#version 300 es
// Arm ASR generic library GLES bindings for a color-only, new sample.
// See MIT.txt for the Arm and AMD copyright notices and terms.
precision highp float;
precision highp int;
uniform vec4 ViewportInfo[1];
uniform highp sampler2D ps0;
in vec4 in_TEXCOORD0;
out vec4 out_Target0;

#define FFXM_SHADER_QUALITY_OPT_UPSCALING_LANCZOS_5TAP 1
#define FFXM_FSR2_OPTION_SHADER_OPT_ULTRA_PERFORMANCE 0
#define FFXM_HALF 0
#define FFXM_STATIC
#define FFXM_PARAMETER_INOUT inout
#define FFXM_UNROLL
#define FfxBoolean bool
#define FfxInt32 int
#define FfxInt32x2 ivec2
#define FfxFloat32 float
#define FfxFloat32x2 vec2
#define FfxFloat32x3 vec3
#define FfxFloat32x4 vec4
#define FFXM_BROADCAST_FLOAT32X2 vec2
#define FFXM_MIN16_F float
#define FFXM_MIN16_F2 vec2
#define FFXM_MIN16_F3 vec3
#define FFXM_MIN16_F4 vec4
#define ffxMin min
#define ffxMax max
#define ffxLerp mix
#define ffxSaturate(x) clamp(x,0.0,1.0)
#define FSR2_EPSILON 0.00001
#define fUpsampleLanczosWeightScale 1.0

struct AccumulationPassCommonParams {
  ivec2 iPxHrPos;
  bool bIsNewSample;
  float fDepthClipFactor;
  float fHrVelocity;
};
struct RectificationBox { vec3 aabbMin; vec3 aabbMax; };
vec2 RenderSize() { return ViewportInfo[0].zw; }
uniform vec2 ratio;
vec2 DownscaleFactor() { return ratio; }
vec2 Jitter() { return vec2(0); }
vec3 LoadPreparedInputColor(ivec2 p) {
  return texelFetch(ps0, clamp(p, ivec2(0), ivec2(RenderSize()) - 1), 0).rgb;
}
void RectificationBoxAddSample(bool first, inout RectificationBox box, vec3 rgb, float weight) {
  box.aabbMin = first ? rgb : min(box.aabbMin, rgb);
  box.aabbMax = first ? rgb : max(box.aabbMax, rgb);
}
// Variance is only consumed by temporal history rectification.
#define RectificationBoxComputeVarianceBoxData(box)
#include "ffxm_fsr2_sample.h"
#include "ffxm_fsr2_upsample.h"

void main() {
  AccumulationPassCommonParams params = AccumulationPassCommonParams(ivec2(gl_FragCoord.xy), true, 0.0, 0.0);
  RectificationBox box = RectificationBox(vec3(1), vec3(0));
  vec4 current = ComputeUpsampledColorAndWeight(params, box, 0.0);
  out_Target0 = vec4(current.rgb, 1.0);
}

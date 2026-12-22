"""Embed the two pinned GLES sources without shipping a shader file loader."""
from pathlib import Path
import sys
import re

root = Path(__file__).resolve().parents[1] / "third_party"
# Upstream uses textureGather (ES 3.1), a variable component index and
# Vulkan-style precision qualifiers on constructors. Use constant RGBA mode.
gsr = (root / "sgsr/sgsr1_shader_mobile.frag").read_text()
gsr = (gsr.replace("300 es", "310 es").replace("int mode =", "const int mode =")
       .replace("highp vec2(", "vec2(").replace("2.181818/sum", "2.181818/max(sum, 0.0001)")
       .replace("aWY.y/aWY.x", "aWY.y/max(aWY.x, 0.0001)")
       .replace("uniform highp vec4 ViewportInfo[1];",
                "uniform highp vec4 ViewportInfo[1];\nuniform mediump float uEdgeSharpness;")
       .replace("float edgeSharpness = EdgeSharpness;",
                "float edgeSharpness = uEdgeSharpness;"))
asr = (root / "asr/spatial.frag").read_text()
# Only the two scalar Lanczos functions from the library sampler are needed.
# Adapt HLSL array syntax and runtime const locals to GLSL ES 3.0.
sample = (root / "asr/ffxm_fsr2_sample.h").read_text()
functions = [re.search(r"FfxFloat32 " + name + r"\(.*?\n}", sample, re.S).group()
             for name in ("Lanczos2ApproxSqNoClamp", "Lanczos2ApproxSq")]
kernel = (root / "asr/ffxm_fsr2_upsample.h").read_text()
kernel = re.sub(r"= \{(FfxInt32x2.*)\};", r"= ivec2[5](\1);", kernel)
kernel = kernel.replace("    const ", "    ").replace("fKernelWeight.xx", "vec2(fKernelWeight)")
asr = asr.replace('#include "ffxm_fsr2_sample.h"', "\n".join(functions))
asr = asr.replace('#include "ffxm_fsr2_upsample.h"', kernel)
asr = re.sub(r"(?<=\d)f\b", "", asr).replace(" - 1;", " - 1.0;").replace(" - 1))", " - 1.0))")
asr = asr.replace("uniform vec2 ratio;", "uniform vec2 ratio;\nuniform float uSharpness;")
asr = asr.replace(
    "  out_Target0 = vec4(current.rgb, 1.0);",
    """  vec3 finalRgb = current.rgb;
  if (uSharpness > 0.0) {
    ivec2 p = ivec2(floor(gl_FragCoord.xy * ratio));
    vec3 n = LoadPreparedInputColor(p + ivec2(0, -1));
    vec3 s = LoadPreparedInputColor(p + ivec2(0, 1));
    vec3 w = LoadPreparedInputColor(p + ivec2(-1, 0));
    vec3 e = LoadPreparedInputColor(p + ivec2(1, 0));
    vec3 mn = min(finalRgb, min(min(n, s), min(w, e)));
    vec3 mx = max(finalRgb, max(max(n, s), max(w, e)));
    vec3 amp = clamp(min(mn, 1.0 - mx) / max(mx, vec3(0.0001)), 0.0, 1.0);
    vec3 wt = sqrt(amp) * (-0.1875 * clamp(uSharpness, 0.0, 1.0));
    finalRgb = clamp((finalRgb + (n + s + w + e) * wt) / (1.0 + 4.0 * wt), 0.0, 1.0);
  }
  out_Target0 = vec4(finalRgb, 1.0);""",
)
rcas = """#version 300 es
precision mediump float;
uniform highp vec4 ViewportInfo[1];
uniform mediump sampler2D ps0;
uniform mediump float uSharpness;
in highp vec4 in_TEXCOORD0;
out vec4 out_Target0;
void main() {
  highp vec2 uv = in_TEXCOORD0.xy;
  highp vec2 px = ViewportInfo[0].xy;
  vec3 c = texture(ps0, uv).rgb;
  vec3 n = texture(ps0, uv + vec2(0.0, -px.y)).rgb;
  vec3 s = texture(ps0, uv + vec2(0.0, px.y)).rgb;
  vec3 w = texture(ps0, uv + vec2(-px.x, 0.0)).rgb;
  vec3 e = texture(ps0, uv + vec2(px.x, 0.0)).rgb;
  vec3 mn = min(c, min(min(n, s), min(w, e)));
  vec3 mx = max(c, max(max(n, s), max(w, e)));
  vec3 amp = clamp(min(mn, 1.0 - mx) / max(mx, vec3(0.0001)), 0.0, 1.0);
  vec3 wt = sqrt(amp) * (-0.1875 * clamp(uSharpness, 0.0, 1.0));
  vec3 sharp = (c + (n + s + w + e) * wt) / (1.0 + 4.0 * wt);
  out_Target0 = vec4(clamp(sharp, 0.0, 1.0), 1.0);
}
"""
Path(sys.argv[1]).write_text(
    'constexpr char gsr[] = R"shader(' + gsr +
    ')shader";\nconstexpr char asr[] = R"shader(' + asr +
    ')shader";\nconstexpr char rcas[] = R"shader(' + rcas + ')shader";\n'
)

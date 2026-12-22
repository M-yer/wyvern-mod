#include "context.hpp"
#include "boost/android_perf.hpp"
#include "boost/render_scale_math.hpp"
#include "boost/upscaler.hpp"
#include "loader/log.hpp"
#include "turbo_shaders.hpp"

#include <cmath>
#include <cstring>

namespace wyvern::turbo {
namespace {
struct World {
  const rd::Frame *frame{};
  Filter filter{};
  bool upscale{}, heat{}, invalidate{}, active{}, redirected{}, disabled{}, reported{};
  PFNGLTEXTUREFOVEATIONPARAMETERSQCOMPROC foveate{};
  GLuint fbo{}, color{}, depth{}, program{}, vao{};
  GLuint sharpenProgram{}, sharpenVao{};
  bool sharpenFailed{};
  int w{}, h{}, outputW{}, outputH{};
  unsigned discard{};
  unsigned frames{};
};
thread_local World world;

void dropTarget() {
  if (world.fbo) glDeleteFramebuffers(1, &world.fbo);
  if (world.color) glDeleteTextures(1, &world.color);
  if (world.depth) glDeleteRenderbuffers(1, &world.depth);
  world.fbo = world.color = world.depth = 0;
}

void disable() {
  if (!world.disabled) logWarn("GL Turbo world redirection disabled, continuing stock GL");
  world.disabled = true;
}

GLuint compile(GLenum type, const char *code) {
  GLuint shader = glCreateShader(type);
  if (!shader) return 0;
  glShaderSource(shader, 1, &code, nullptr);
  glCompileShader(shader);
  GLint ok = 0;
  glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
  if (ok) return shader;
  char message[512]{};
  glGetShaderInfoLog(shader, sizeof message, nullptr, message);
  logWarn("GL Turbo shader disabled: %s", message);
  glDeleteShader(shader);
  return 0;
}

bool makeShaderProgram(bool gsrMode, const char *fragSrc, GLuint &outProg, GLuint &outVao, const char *label) {
  const std::string vs = std::string(gsrMode ? "#version 310 es\nlayout(location=0) " : "#version 300 es\n") +
    R"(out highp vec4 in_TEXCOORD0;
       void main() {
         vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
         gl_Position = vec4(p * 2.0 - 1.0, 0, 1);
         in_TEXCOORD0 = vec4(p, 0, 1);
       })";
  const GLuint vertex = compile(GL_VERTEX_SHADER, vs.c_str());
  const GLuint fragment = compile(GL_FRAGMENT_SHADER, fragSrc);
  GLint ok = 0;
  GLuint prog = 0, vao = 0;
  if (vertex && fragment) {
    prog = glCreateProgram();
    if (prog) {
      glAttachShader(prog, vertex);
      glAttachShader(prog, fragment);
      glLinkProgram(prog);
      glGetProgramiv(prog, GL_LINK_STATUS, &ok);
      if (ok) glGenVertexArrays(1, &vao);
    }
  }
  glDeleteShader(vertex);
  glDeleteShader(fragment);
  if (error(label) || !ok || !vao) {
    if (prog) glDeleteProgram(prog);
    if (vao) glDeleteVertexArrays(1, &vao);
    return false;
  }
  outProg = prog;
  outVao = vao;
  return true;
}

bool makeProgram() {
  const bool gsrMode = world.filter == Filter::Gsr;
  if (!makeShaderProgram(gsrMode, gsrMode ? gsr : asr, world.program, world.vao, "GL upscaler setup")) {
    logWarn("Vendor upscaler disabled, using bilinear");
    world.filter = Filter::Linear;
    return false;
  }
  return true;
}

// Foveation cannot be undone. Only mark a private texture before its first use.
bool foveate() {
  constexpr int bits = GL_FOVEATION_ENABLE_BIT_QCOM | GL_FOVEATION_SCALED_BIN_METHOD_BIT_QCOM;
  GLint features = 0, points = 0;
  glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_FOVEATED_FEATURE_QUERY_QCOM, &features);
  glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_FOVEATED_NUM_FOCAL_POINTS_QUERY_QCOM, &points);
  if (error("QCOM feature query") || (features & bits) != bits || points < 1) return false;
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_FOVEATED_FEATURE_BITS_QCOM, bits);
  if (error("QCOM enable")) return false;
  world.foveate(world.color, 0, 0, 0.f, 0.f, 4.f, 4.f, 2.f);
  return !error("QCOM parameters");
}

bool prepare(int w, int h) {
  if (world.fbo && w == world.w && h == world.h) return true;
  if (w == world.outputW && world.program) {
    glDeleteProgram(world.program);
    glDeleteVertexArrays(1, &world.vao);
    world.program = world.vao = 0;
  }
  dropTarget();
  GLint texture = 0, renderbuffer = 0;
  glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture);
  glGetIntegerv(GL_RENDERBUFFER_BINDING, &renderbuffer);
  if (error("GL target state")) return false;
  world.w = w;
  world.h = h;
  glGenFramebuffers(1, &world.fbo);
  glGenTextures(1, &world.color);
  glGenRenderbuffers(1, &world.depth);
  if (error("GL target allocation") || !world.color || !world.fbo || !world.depth) return false;
  glBindTexture(GL_TEXTURE_2D, world.color);
  glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, w, h);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glBindRenderbuffer(GL_RENDERBUFFER, world.depth);
  glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h);
  bool ok = !error("GL target storage");
  if (ok && world.foveate) ok = foveate();
  glBindTexture(GL_TEXTURE_2D, texture);
  glBindRenderbuffer(GL_RENDERBUFFER, renderbuffer);
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, world.fbo);
  glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, world.color, 0);
  glFramebufferRenderbuffer(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, world.depth);
  const auto completeness = glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER);
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
  if (error("GL world target") || !ok || completeness != GL_FRAMEBUFFER_COMPLETE) {
    dropTarget();
    if (!world.foveate) return false;
    world.foveate = nullptr;
    logWarn("QCOM foveation disabled: unsupported texture configuration");
    return prepare(w, h);
  }
  if (world.filter != Filter::Linear && !world.program && w < world.outputW) makeProgram();
  logInfo("GL world %dx%d -> %dx%d, filter=%s, foveation=%d", w, h, world.outputW, world.outputH,
          world.program ? (world.filter == Filter::Gsr ? "SGSR1" : "Arm ASR spatial") : "bilinear",
          world.foveate != nullptr);
  return true;
}

void invalidate() {
  if (!world.invalidate) return;
  GLenum attachments[2];
  int n = 0;
  if (!(world.discard & 0x0800)) attachments[n++] = world.redirected ? GL_DEPTH_ATTACHMENT : GL_DEPTH;
  if (!(world.discard & 0x1000)) attachments[n++] = world.redirected ? GL_STENCIL_ATTACHMENT : GL_STENCIL;
  if (n) glInvalidateFramebuffer(GL_DRAW_FRAMEBUFFER, n, attachments);
  if (error("Depth/stencil invalidate")) {
    world.invalidate = false;
    logWarn("Depth/stencil invalidate disabled");
  }
}

bool draw(GLuint progId, GLuint vaoId, Filter filterMode, int sharpening) {
  GLint program = 0, unit = 0, texture = 0, sampler = 0, vao = 0;
  GLboolean mask[4]{};
  glGetIntegerv(GL_CURRENT_PROGRAM, &program);
  glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
  glGetIntegerv(GL_ACTIVE_TEXTURE, &unit);
  glGetBooleanv(GL_COLOR_WRITEMASK, mask);
  if (error("Upscaler state")) return false;
  glActiveTexture(GL_TEXTURE0);
  glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture);
  glGetIntegerv(GL_SAMPLER_BINDING, &sampler);
  constexpr GLenum flags[] = {GL_BLEND, GL_CULL_FACE, GL_DEPTH_TEST, GL_STENCIL_TEST,
                               GL_RASTERIZER_DISCARD, GL_SAMPLE_COVERAGE, GL_SAMPLE_ALPHA_TO_COVERAGE};
  GLboolean restore[std::size(flags)]{};
  for (size_t i = 0; i < std::size(flags); ++i) {
    restore[i] = glIsEnabled(flags[i]);
    if (restore[i]) glDisable(flags[i]);
  }
  glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  glUseProgram(progId);
  glBindVertexArray(vaoId);
  glBindTexture(GL_TEXTURE_2D, world.color);
  glBindSampler(0, 0);
  if (filterMode == Filter::Asr) {
    glUniform2f(glGetUniformLocation(progId, "ratio"), float(world.w)/world.outputW, float(world.h)/world.outputH);
    glUniform1f(glGetUniformLocation(progId, "uSharpness"), boost::sharpeningToStrength(sharpening));
  } else if (filterMode == Filter::Gsr) {
    glUniform1f(glGetUniformLocation(progId, "uEdgeSharpness"), boost::sharpeningToEdgeSharpness(sharpening));
  } else {
    glUniform1f(glGetUniformLocation(progId, "uSharpness"), boost::sharpeningToStrength(sharpening));
  }
  glUniform1i(glGetUniformLocation(progId, "ps0"), 0);
  glUniform4f(glGetUniformLocation(progId, "ViewportInfo[0]"),
              1.f/world.w, 1.f/world.h, world.w, world.h);
  const bool ready = !error("Upscaler bindings");
  if (ready) glDrawArrays(GL_TRIANGLES, 0, 3);
  glBindSampler(0, sampler);
  glBindTexture(GL_TEXTURE_2D, texture);
  glActiveTexture(unit);
  glUseProgram(program);
  glBindVertexArray(vao);
  glColorMask(mask[0], mask[1], mask[2], mask[3]);
  for (size_t i = 0; i < std::size(flags); ++i) if (restore[i]) glEnable(flags[i]);
  return !error("Upscaler draw") && ready;
}

void resolve() {
  if (!world.active) return;
  world.active = false;
  GLint bound = 0;
  glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &bound);
  if (GLuint(bound) != (world.redirected ? world.fbo : 0)) {
    disable();
    return;
  }
  if (error("GL world pass")) disable();
  if (!world.disabled) invalidate();
  if (!world.redirected) return;
  world.redirected = false;
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
  glViewport(0, 0, world.outputW, world.outputH);
  const bool scissor = glIsEnabled(GL_SCISSOR_TEST);
  if (scissor) glDisable(GL_SCISSOR_TEST);
  const int sharpening = boost::turboSharpening();
  bool drew = false;
  if (world.program) {
    if (!world.disabled && draw(world.program, world.vao, world.filter, sharpening)) {
      drew = true;
    } else {
      glDeleteProgram(world.program);
      glDeleteVertexArrays(1, &world.vao);
      world.program = world.vao = 0;
      world.filter = Filter::Linear;
      logWarn("Vendor upscaler disabled, retrying bilinear");
    }
  }
  if (!drew && !world.program && !world.disabled &&
      world.w < world.outputW && boost::sharpeningRequiresPass(sharpening)) {
    if (!world.sharpenProgram && !world.sharpenFailed) {
      if (makeShaderProgram(false, rcas, world.sharpenProgram, world.sharpenVao, "GL RCAS setup")) {
        logInfo("GL world RCAS sharpening enabled");
      } else {
        world.sharpenFailed = true;
        logWarn("RCAS sharpening disabled, using bilinear");
      }
    }
    if (world.sharpenProgram) {
      if (draw(world.sharpenProgram, world.sharpenVao, Filter::Linear, sharpening)) {
        drew = true;
      } else {
        glDeleteProgram(world.sharpenProgram);
        glDeleteVertexArrays(1, &world.sharpenVao);
        world.sharpenProgram = world.sharpenVao = 0;
        world.sharpenFailed = true;
        logWarn("RCAS sharpening disabled, retrying bilinear");
      }
    }
  }
  if (!drew) {
    GLint read = 0;
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, world.fbo);
    glBlitFramebuffer(0, 0, world.w, world.h, 0, 0, world.outputW, world.outputH,
                      GL_COLOR_BUFFER_BIT, GL_LINEAR);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, read);
  }
  if (scissor) glEnable(GL_SCISSOR_TEST);
  if (error("GL world resolve")) disable();
}

bool perspective(const rd::View &v) {
  const auto &p = v.proj[0].val;
  return v.fbh.idx == 0xffff && std::abs(p[15]) < .001f && std::abs(std::abs(p[11]) - 1.f) < .001f;
}
}  // namespace

void initWorld(const Config &cfg, Filter filter, bool qcom) {
  world.upscale = cfg.turboUpscale;
  world.heat = cfg.turboHeat;
  world.invalidate = cfg.turboInvalidate;
  if (world.upscale) world.filter = filter;
  if (cfg.turboFoveation) {
    if (filter == Filter::Gsr && qcom)
      world.foveate = reinterpret_cast<decltype(world.foveate)>(eglGetProcAddress("glTextureFoveationParametersQCOM"));
    if (!world.foveate) logWarn("Foveation disabled: Adreno GL_QCOM_texture_foveated unavailable");
  }
}

void startWorld(const rd::Frame *frame) {
  if (!world.disabled && (world.upscale || world.heat || world.foveate || world.invalidate)) world.frame = frame;
}

void viewport(int x, int y, int width, int height, const rd::View *view) {
  const auto *frame = world.frame;
  if (!frame || world.disabled) return glViewport(x,y,width,height);
  const auto offset = reinterpret_cast<uintptr_t>(view) - reinterpret_cast<uintptr_t>(frame->view);
  if (offset >= sizeof frame->view || offset % sizeof(rd::View)) {
    resolve();
    disable();
    return glViewport(x,y,width,height);
  }
  const bool full = !x && !y && width == int(frame->resolution.width) && height == int(frame->resolution.height);
  const bool scene = full && perspective(*view);
  if (world.active && !scene) resolve();
  if (world.disabled) return glViewport(x,y,width,height);
  // Never redirect a load, a post-process texture, an MSAA backbuffer or UI.
  if (!world.active && scene && (view->clear.flags & 3) == 3 && !view->scissor.width && !view->scissor.height) {
    GLint bound = 0, samples = 0;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &bound);
    glGetIntegerv(GL_SAMPLES, &samples);
    if (error("GL world probe")) disable();
    else if (!bound && !samples) {
      const int scale = (world.upscale || world.heat) ? boost::turboScale() : 100;
      const auto size = boost::computeScaledDimensions(width, height, scale);
      world.outputW = width;
      world.outputH = height;
      if (size.valid && (size.width < width || world.foveate)) {
        if (prepare(size.width, size.height)) {
          glBindFramebuffer(GL_DRAW_FRAMEBUFFER, world.fbo);
          world.redirected = !error("GL world bind");
        }
        if (!world.redirected) {
          glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
          disable();
        }
      }
      world.active = !world.disabled && (world.redirected || world.invalidate);
      if (world.active && !world.reported) {
        logInfo("GL world matched, depth/stencil invalidate=%d", world.invalidate);
        world.reported = true;
      }
    }
  }
  if (world.active) world.discard = view->clear.flags;
  if (world.active && world.redirected) {
    glViewport(0, 0, world.w, world.h);
    if (!error("Scaled viewport")) return;
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    world.active = world.redirected = false;
    disable();
  }
  glViewport(x, y, width, height);
}

void beforeBind(GLenum target) {
  if (world.active && target != GL_READ_FRAMEBUFFER) resolve();
}

void finishWorld() {
  resolve();
  if (world.frame && !world.reported && ++world.frames == 300)
    logWarn("No eligible direct world pass in first 300 submits, continuing stock GL");
  world.frame = nullptr;
}

void freeWorld(bool current) {
  if (current) {
    dropTarget();
    if (world.vao) glDeleteVertexArrays(1, &world.vao);
    if (world.program) glDeleteProgram(world.program);
    if (world.sharpenVao) glDeleteVertexArrays(1, &world.sharpenVao);
    if (world.sharpenProgram) glDeleteProgram(world.sharpenProgram);
  }
  world = {};
}
}  // namespace wyvern::turbo

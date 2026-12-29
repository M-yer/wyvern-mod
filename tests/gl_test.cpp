#include "turbo/context.hpp"
#include "loader/metrics.hpp"
#include "loader/log.hpp"
#include <cassert>
#include <cstdio>
#include <fstream>
#include <memory>

using namespace wyvern;
using namespace turbo;
int scale = 75;
int sharpening = 0;
// Linked with --wrap so the default-config frame and sharpening=0 can prove Wyvern issued no extra GL calls/passes.
int glCalls = 0;
int glProgramCalls = 0;
int glDrawCalls = 0;
extern "C" {
const GLubyte *__real_glGetString(GLenum);
GLenum __real_glGetError();
void __real_glGetIntegerv(GLenum, GLint *);
GLsync __real_glFenceSync(GLenum, GLbitfield);
void __real_glUseProgram(GLuint);
void __real_glDrawArrays(GLenum, GLint, GLsizei);
const GLubyte *__wrap_glGetString(GLenum e) { ++glCalls; return __real_glGetString(e); }
GLenum __wrap_glGetError() { ++glCalls; return __real_glGetError(); }
void __wrap_glGetIntegerv(GLenum e, GLint *v) { ++glCalls; __real_glGetIntegerv(e, v); }
GLsync __wrap_glFenceSync(GLenum e, GLbitfield f) { ++glCalls; return __real_glFenceSync(e, f); }
void __wrap_glUseProgram(GLuint p) { ++glProgramCalls; __real_glUseProgram(p); }
void __wrap_glDrawArrays(GLenum m, GLint f, GLsizei c) { ++glDrawCalls; __real_glDrawArrays(m, f, c); }
}
namespace wyvern::boost {
int turboScale() { return ::scale; }
int turboSharpening() { return ::sharpening; }
}

int main() {
  assert(filterFor("Qualcomm","Adreno (TM) 610") == Filter::Gsr);
  assert(filterFor("ARM","Mali-G57") == Filter::Asr);
  assert(filterFor("ARM","Immortalis-G720") == Filter::Asr);
  assert(filterFor("Mesa","llvmpipe") == Filter::Linear);
  assert(!hasExtension("GL_QCOM_texture_foveated2","GL_QCOM_texture_foveated"));
  assert(hasExtension("a GL_QCOM_texture_foveated b","GL_QCOM_texture_foveated"));
  EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
  assert(eglInitialize(d, nullptr, nullptr));
  const EGLint attr[] = {EGL_SURFACE_TYPE,EGL_PBUFFER_BIT,EGL_RENDERABLE_TYPE,EGL_OPENGL_ES3_BIT,
    EGL_RED_SIZE,8,EGL_GREEN_SIZE,8,EGL_BLUE_SIZE,8,EGL_DEPTH_SIZE,24,EGL_STENCIL_SIZE,8,EGL_NONE};
  EGLConfig config;
  EGLint n;
  assert(eglChooseConfig(d, attr, &config, 1, &n) && n);
  EGLint size[] = {EGL_WIDTH,128,EGL_HEIGHT,128,EGL_NONE};
  EGLint ver[] = {EGL_CONTEXT_CLIENT_VERSION,3,EGL_NONE};
  auto surface = eglCreatePbufferSurface(d,config,size);
  auto context = eglCreateContext(d,config,EGL_NO_CONTEXT,ver);
  assert(eglMakeCurrent(d,surface,surface,context));

  const char *log = "scripts/.build/gl-test.log";
  std::remove(log);
  logInit(log);
  auto frame = std::make_unique<rd::Frame>();
  frame->resolution = {128,128,0};
  auto &scene = frame->view[0];
  scene.proj[0].val[11] = -1;
  scene.fbh.idx = 0xffff;
  scene.clear.flags = 3;
  auto &hud = frame->view[1];
  hud.fbh.idx = 0xffff;
  hud.proj[0].val[15] = 1;
  Config cfg;
  cfg.renderer = RendererMode::GlTurbo;
  cfg.turboUpscale = cfg.turboInvalidate = cfg.turboFoveation = cfg.measure = true;
  metrics::reset(true);
  for (auto type : {Filter::Linear, Filter::Gsr, Filter::Asr}) {
    initWorld(cfg,type,false);
    startWorld(frame.get());
    GLint bound, vp[4];
    scene.fbh.idx = 3;
    viewport(0,0,128,128,&scene);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING,&bound);
    assert(!bound);
    scene.fbh.idx = 0xffff;
    viewport(0,0,128,128,&scene);
    glGetIntegerv(GL_VIEWPORT,vp);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING,&bound);
    assert(bound && vp[2] == 96 && vp[3] == 96);
    glClearColor(1,0,0,1);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glEnable(GL_SCISSOR_TEST);
    glScissor(48,0,48,96);
    glClearColor(0,1,0,1);
    glClear(GL_COLOR_BUFFER_BIT);
    glEnable(GL_BLEND);
    glEnable(GL_DEPTH_TEST);
    glActiveTexture(GL_TEXTURE3);
    glColorMask(0,1,0,0);
    const int drawsBefore = glDrawCalls;
    const int progsBefore = glProgramCalls;
    viewport(0,0,128,128,&hud);
    if (type == Filter::Linear) {
      // sharpening == 0 must add zero shader pass on bilinear blit.
      assert(glDrawCalls == drawsBefore && glProgramCalls == progsBefore);
    } else {
      assert(glDrawCalls == drawsBefore + 1);
    }
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING,&bound);
    glGetIntegerv(GL_VIEWPORT,vp);
    assert(!bound && vp[2] == 128);
    GLint active;
    GLboolean mask[4];
    glGetIntegerv(GL_ACTIVE_TEXTURE,&active);
    glGetBooleanv(GL_COLOR_WRITEMASK, mask);
    assert(active == GL_TEXTURE3 && mask[1] && !mask[0] && !mask[2] && !mask[3]);
    assert(glIsEnabled(GL_BLEND) && glIsEnabled(GL_SCISSOR_TEST) && glIsEnabled(GL_DEPTH_TEST));
    glColorMask(1,1,1,1);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_SCISSOR_TEST);
    unsigned char pixel[4];
    glReadPixels(1,1,1,1,GL_RGBA,GL_UNSIGNED_BYTE,pixel);
    assert(pixel[0] > 250 && pixel[1] < 4);
    glReadPixels(126,126,1,1,GL_RGBA,GL_UNSIGNED_BYTE,pixel);
    assert(pixel[1] > 250 && pixel[0] < 4);
    finishWorld();
    freeWorld(true);
    assert(glGetError() == GL_NO_ERROR);
  }

  // Live sharpening test: 0 adds no pass on bilinear; >0 runs RCAS pass live; 0 disables it live;
  // SGSR1 and Arm ASR also accept live sharpening without GL errors.
  for (auto type : {Filter::Linear, Filter::Gsr, Filter::Asr}) {
    sharpening = 0;
    initWorld(cfg, type, false);
    // Frame 1: sharpening = 0
    startWorld(frame.get());
    viewport(0, 0, 128, 128, &scene);
    glClearColor(0.4f, 0.4f, 0.4f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glEnable(GL_SCISSOR_TEST);
    glScissor(48, 0, 48, 96);
    glClearColor(0.6f, 0.6f, 0.6f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glDisable(GL_SCISSOR_TEST);
    const int draws0 = glDrawCalls;
    const int progs0 = glProgramCalls;
    viewport(0, 0, 128, 128, &hud);
    if (type == Filter::Linear) {
      assert(glDrawCalls == draws0 && glProgramCalls == progs0);
    }
    finishWorld();

    // Frame 2: live sharpening = 80
    sharpening = 80;
    startWorld(frame.get());
    viewport(0, 0, 128, 128, &scene);
    glClearColor(0.4f, 0.4f, 0.4f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glEnable(GL_SCISSOR_TEST);
    glScissor(48, 0, 48, 96);
    glClearColor(0.6f, 0.6f, 0.6f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glDisable(GL_SCISSOR_TEST);
    const int draws1 = glDrawCalls;
    viewport(0, 0, 128, 128, &hud);
    assert(glDrawCalls == draws1 + 1);
    unsigned char flatL[4]{}, flatR[4]{};
    glReadPixels(4, 64, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, flatL);
    glReadPixels(120, 64, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, flatR);
    assert(flatL[0] >= 98 && flatL[0] <= 106);
    assert(flatR[0] >= 149 && flatR[0] <= 157);
    finishWorld();

    // Frame 3: live sharpening back to 0 -> Linear returns to zero shader pass.
    sharpening = 0;
    startWorld(frame.get());
    viewport(0, 0, 128, 128, &scene);
    glClearColor(0.4f, 0.4f, 0.4f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    const int draws2 = glDrawCalls;
    const int progs2 = glProgramCalls;
    viewport(0, 0, 128, 128, &hud);
    if (type == Filter::Linear) {
      assert(glDrawCalls == draws2 && glProgramCalls == progs2);
    }
    finishWorld();
    freeWorld(true);
    assert(glGetError() == GL_NO_ERROR);
  }
  sharpening = 0;

  // Deliberately inject an error during a private pass. Subsequent views
  // must be stock, with no stale FBO, even when scaling remains requested.
  initWorld(cfg,Filter::Linear,false);
  startWorld(frame.get());
  viewport(0,0,128,128,&scene);
  glEnable(0xffffffff);
  finishWorld();
  startWorld(frame.get());
  viewport(0,0,128,128,&scene);
  GLint actual = -1;
  glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING,&actual);
  assert(actual == 0 && glGetError() == GL_NO_ERROR);
  finishWorld();
  freeWorld(true);
  scale = 100;
  for (int i=0; i<12; ++i) {
    begin(cfg,frame.get());
    viewport(0,0,128,128,&scene);
    GLint fbo;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING,&fbo);
    assert(!fbo);
    glClear(GL_COLOR_BUFFER_BIT);
    end();
    glFinish(); // host test only
    pollFence();
    metrics::present();
  }
  const auto report = metrics::summary();
  assert(report.find("GPU unavailable") == std::string::npos);
  if (std::getenv("WYVERN_EXPECT_FENCE")) assert(report.find("fence estimate") != report.npos);
  release();

  // Fresh install: Vulkan, Boost on, Measure off. Simulate the wrapper order
  // of measuredSubmit/measuredFlip and require it to be inert.
  {
    Config def;
    assert(def.renderer == RendererMode::Vulkan && !def.strictVulkan && def.boostEnabled && !def.measure);
    assert(def.renderScale == 100 && def.sharpening == 0);
    assert(!def.turboHeat && !def.turboUpscale && !def.turboFoveation && !def.turboInvalidate && def.turboCap == "off");
    metrics::reset(def.measure);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(3, 5, 100, 90);
    glEnable(GL_SCISSOR_TEST);
    glScissor(1, 2, 30, 40);
    glEnable(0xffffffff);  // a pending game error must survive the frame untouched
    for (int i = 0; i < 30; ++i) {
      const int before = glCalls;
      begin(def, frame.get());
      viewport(0, 0, 128, 128, &scene);  // stock shim path: plain glViewport only
      glViewport(3, 5, 100, 90);
      end();
      pollFence();
      metrics::present();
      assert(glCalls == before);
      assert(eglSwapBuffers(d, surface));
    }
    GLint vp[4], sc[4], fbo = -1, query = -1;
    __real_glGetIntegerv(GL_VIEWPORT, vp);
    __real_glGetIntegerv(GL_SCISSOR_BOX, sc);
    __real_glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &fbo);
    assert(vp[0] == 3 && vp[1] == 5 && vp[2] == 100 && vp[3] == 90);
    assert(sc[0] == 1 && sc[1] == 2 && sc[2] == 30 && sc[3] == 40 && glIsEnabled(GL_SCISSOR_TEST));
    assert(fbo == 0);
    assert(__real_glGetError() == GL_INVALID_ENUM && __real_glGetError() == GL_NO_ERROR);
    const auto *ext = reinterpret_cast<const char *>(__real_glGetString(GL_EXTENSIONS));
    if (hasExtension(ext, "GL_EXT_disjoint_timer_query")) {
      auto get = reinterpret_cast<PFNGLGETQUERYIVEXTPROC>(eglGetProcAddress("glGetQueryivEXT"));
      get(GL_TIME_ELAPSED_EXT, GL_CURRENT_QUERY_EXT, &query);
      assert(query == 0);
    }
    assert(metrics::summary() == "Measurement off");
    glDisable(GL_SCISSOR_TEST);
    std::puts("[PASS] default config: no GL calls, viewport/scissor/FBO and game errors untouched, 30 frames presented");
  }
  logShutdown();
  std::ifstream file(log);
  const std::string text{std::istreambuf_iterator<char>(file),{}};
  for (const char *expected : {"filter=SGSR1","filter=Arm ASR spatial","filter=bilinear","Foveation disabled"})
    assert(text.find(expected) != text.npos);
  assert(text.find("GL world pass GL error") != text.npos);
  assert(text.find("GL Turbo world redirection disabled") != text.npos);
  assert(text.find("GL error") == text.rfind("GL error"));
  assert(eglMakeCurrent(d,EGL_NO_SURFACE,EGL_NO_SURFACE,EGL_NO_CONTEXT));
  eglDestroyContext(d,context);
  eglDestroySurface(d,surface);
  eglTerminate(d);
  std::puts("[PASS] GLES timing, 3 filters, world pixels, native HUD, binding and state restoration");
}

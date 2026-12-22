#include "context.hpp"
#include "loader/log.hpp"
#include "loader/metrics.hpp"
#include "loader/status.hpp"

#include <array>
#include <cctype>

namespace wyvern::turbo {

bool hasExtension(std::string_view list, std::string_view name) {
  while (!list.empty()) {
    auto end = list.find(' ');
    if (list.substr(0, end) == name) return true;
    if (end == list.npos) break;
    list.remove_prefix(end + 1);
  }
  return false;
}

Filter filterFor(std::string_view vendor, std::string_view renderer) {
  std::string name = std::string(vendor) + " " + std::string(renderer);
  for (char &c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  if (name.find("adreno") != name.npos) return Filter::Gsr;
  if (name.find("mali") != name.npos || name.find("immortalis") != name.npos) return Filter::Asr;
  return Filter::Linear;
}

bool error(const char *feature) {
  const GLenum code = glGetError();
  if (!code) return false;
  logWarn("%s GL error %#x", feature, code);
  for (int i = 0; i < 8 && glGetError(); ++i) {}
  return true;
}

namespace {
struct Query {
  GLuint id{};
  GLsync fence{};
  int64_t start{};
  bool pending{};
};
struct Context {
  EGLContext handle{};
  bool supported{}, timer{}, fence{}, turbo{};
  std::array<Query, 6> queue{};
  Query *active{};
  PFNGLGENQUERIESEXTPROC gen{};
  PFNGLDELETEQUERIESEXTPROC del{};
  PFNGLBEGINQUERYEXTPROC begin{};
  PFNGLENDQUERYEXTPROC end{};
  PFNGLGETQUERYIVEXTPROC get{};
  PFNGLGETQUERYOBJECTUIVEXTPROC ready{};
  PFNGLGETQUERYOBJECTUI64VEXTPROC result{};
};
thread_local Context ctx;
thread_local bool inSubmit;

void timerOff() {
  if (ctx.timer) logWarn("GL timer disabled, using fence estimates");
  ctx.timer = false;
  for (auto &q : ctx.queue) {
    if (q.id) ctx.del(1, &q.id);
    q = {};
  }
  ctx.active = nullptr;
}

void fenceOff() {
  logWarn("GL fence timing disabled");
  ctx.fence = false;
  for (auto &q : ctx.queue) {
    if (q.fence) glDeleteSync(q.fence);
    q = {};
  }
}

void init(const Config &cfg) {
  const auto str = [](GLenum what) {
    auto *s = glGetString(what);
    return s ? reinterpret_cast<const char *>(s) : "";
  };
  const std::string_view version = str(GL_VERSION);
  const auto *vendor = str(GL_VENDOR);
  const auto *renderer = str(GL_RENDERER);
  const std::string_view extensions = str(GL_EXTENSIONS);
  ctx.turbo = cfg.renderer == RendererMode::GlTurbo;
  if (ctx.turbo) {
    status::setMode(RendererMode::GlTurbo, renderer);
    logInfo("GL_VENDOR=%s GL_RENDERER=%s GL_VERSION=%s", vendor, renderer, version.data());
    for (size_t i = 0; i < extensions.size(); i += 800)
      logInfo("GL_EXTENSIONS[%zu]=%.800s", i, extensions.data() + i);
  }
  if (error("GL probe") || !version.starts_with("OpenGL ES 3.")) {
    logWarn("GL measurement and world features disabled for this context");
    return;
  }
  ctx.supported = true;
  if (ctx.turbo) initWorld(cfg, filterFor(vendor, renderer), hasExtension(extensions, "GL_QCOM_texture_foveated"));
  if (!cfg.measure) return;
  ctx.fence = true;
  if (hasExtension(extensions, "GL_EXT_disjoint_timer_query")) {
#define GET(field, fn) ctx.field = reinterpret_cast<decltype(ctx.field)>(eglGetProcAddress(#fn))
    GET(gen, glGenQueriesEXT);
    GET(del, glDeleteQueriesEXT);
    GET(begin, glBeginQueryEXT);
    GET(end, glEndQueryEXT);
    GET(get, glGetQueryivEXT);
    GET(ready, glGetQueryObjectuivEXT);
    GET(result, glGetQueryObjectui64vEXT);
#undef GET
    if (ctx.gen && ctx.del && ctx.begin && ctx.end && ctx.get && ctx.ready && ctx.result) {
      GLint bits = 0;
      ctx.get(GL_TIME_ELAPSED_EXT, GL_QUERY_COUNTER_BITS_EXT, &bits);
      ctx.timer = !error("GL timer probe") && bits > 0;
    }
  }
  logInfo("GPU timing %s", ctx.timer ? "GL_EXT_disjoint_timer_query" : "timer unavailable, GL fence estimate");
}

void poll() {
  if (ctx.timer) {
    GLint disjoint = 0;
    glGetIntegerv(GL_GPU_DISJOINT_EXT, &disjoint);
    if (error("GL disjoint")) return timerOff();
    if (disjoint) {
      for (auto &q : ctx.queue) q.pending = false;
      return;
    }
  }
  for (auto &q : ctx.queue) {
    if (!q.pending) continue;
    if (ctx.timer) {
      GLuint ready = 0;
      ctx.ready(q.id, GL_QUERY_RESULT_AVAILABLE_EXT, &ready);
      if (error("GL timer availability")) return timerOff();
      if (!ready) continue;
      GLuint64 elapsed = 0;
      ctx.result(q.id, GL_QUERY_RESULT_EXT, &elapsed);
      if (error("GL timer result")) return timerOff();
      metrics::gpu(elapsed, metrics::Source::Timer);
    } else {
      const auto state = glClientWaitSync(q.fence, 0, 0);
      if (error("GL fence wait") || state == GL_WAIT_FAILED) return fenceOff();
      if (state == GL_TIMEOUT_EXPIRED) continue;
      glDeleteSync(q.fence);
      q.fence = nullptr;
      metrics::gpu(metrics::now() - q.start, metrics::Source::Fence);
    }
    q.pending = false;
  }
}
}  // namespace

void release() {
  bool current = ctx.handle && ctx.handle == eglGetCurrentContext();
  if (current) {
    for (auto &q : ctx.queue) {
      if (q.id) ctx.del(1, &q.id);
      if (q.fence) glDeleteSync(q.fence);
    }
  }
  freeWorld(current);
  ctx = {};
  inSubmit = false;
}

void begin(const Config &cfg, const rd::Frame *frame) {
  // Normal GL without Measure must stay stock: no EGL or GL calls at all.
  if (!cfg.measure && cfg.renderer != RendererMode::GlTurbo) return;
  const EGLContext current = eglGetCurrentContext();
  if (!current) {
    if (ctx.handle) release();
    return;
  }
  if (ctx.handle != current) {
    release();
    ctx.handle = current;
    init(cfg);
  }
  if (!ctx.supported) return;
  inSubmit = true;
  if (ctx.turbo) startWorld(frame);
  if (!cfg.measure) return;
  poll();
  if (!ctx.fence) return;
  for (auto &q : ctx.queue) {
    if (q.pending) continue;
    if (ctx.timer) {
      GLint other = 0;
      ctx.get(GL_TIME_ELAPSED_EXT, GL_CURRENT_QUERY_EXT, &other);
      if (error("GL timer state") || other) return timerOff();
      if (!q.id) ctx.gen(1, &q.id);
      if (error("GL timer allocation") || !q.id) return timerOff();
      ctx.begin(GL_TIME_ELAPSED_EXT, q.id);
      if (error("GL timer begin")) return timerOff();
    } else q.start = metrics::now();
    ctx.active = &q;
    break;
  }
}

void end() {
  if (!inSubmit) return;
  inSubmit = false;
  if (ctx.handle != eglGetCurrentContext()) return release();
  if (ctx.turbo) finishWorld();
  Query *q = ctx.active;
  ctx.active = nullptr;
  if (!q) return;
  if (ctx.timer) {
    ctx.end(GL_TIME_ELAPSED_EXT);
    if (error("GL timer end")) return timerOff();
  } else {
    q->fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    if (error("GL fence insert") || !q->fence) return fenceOff();
  }
  q->pending = true;
}

void pollFence() {
  if (ctx.fence && !ctx.timer && ctx.handle == eglGetCurrentContext()) poll();
}
}  // namespace wyvern::turbo

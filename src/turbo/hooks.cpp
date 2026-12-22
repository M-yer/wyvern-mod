#include "context.hpp"
#include "sites.hpp"
#include "loader/log.hpp"
#include <pl/memory/Hook.hpp>
#include <atomic>

namespace wyvern::turbo {
namespace {
void *viewChain{}, *bindChain{};
pl::memory::HookHandle viewHook, bindHook;
std::atomic<uintptr_t> expectedReturn{};
extern "C" void wyvern_viewport();

// Call through Wyvern's own imports so internal FBOs and the fullscreen draw
// cannot recursively enter Minecraft's PLT hooks.
void bind(GLenum target, GLuint id) {
  beforeBind(target);
  glBindFramebuffer(target, id);
}
}

extern "C" void wyvern_viewport_dispatch(GLint x, GLint y, GLsizei w, GLsizei h,
                                         const rd::View *view, uintptr_t caller) {
  if (caller == expectedReturn.load()) viewport(x, y, w, h, view);
  else glViewport(x, y, w, h);
}

void uninstall() {
  expectedReturn = 0;
  viewHook.reset();
  bindHook.reset();
}

void install(const Targets &targets, const Config &config) {
  const auto base = targets.base;
  const auto &sites = targets.build->turbo;
  if (!config.turboUpscale && !config.turboHeat && !config.turboFoveation && !config.turboInvalidate) return;
  if (!sitesMatch(base, sites)) {
    logWarn("GL Turbo world features disabled: unexpected GL imports");
    return;
  }
  bindHook = pl::memory::HookHandle(reinterpret_cast<void *>(base + sites.bindPlt),
                                    reinterpret_cast<void *>(&bind), &bindChain);
  if (bindHook.installed()) {
    viewHook = pl::memory::HookHandle(reinterpret_cast<void *>(base + sites.viewportPlt),
                                     reinterpret_cast<void *>(&wyvern_viewport), &viewChain);
  }
  if (!viewHook.installed()) {
    uninstall();
    logWarn("GL Turbo world features disabled: missing view hooks");
    return;
  }
  expectedReturn = base + sites.viewportReturn;
  logInfo("GL Turbo world hooks installed");
}
}

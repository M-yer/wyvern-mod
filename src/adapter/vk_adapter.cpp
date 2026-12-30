#include "adapter/vk_adapter.hpp"

#include "abi/rd_1_26_70.h"
#include "adapter/frame_walker.hpp"
#include "adapter/gl_recovery.hpp"
#include "vk/gpu_quirks.h"
#include "adapter/resource_table.hpp"
#include "adapter/view_rect.hpp"
#include "boost/android_perf.hpp"
#include "loader/fps_overlay.hpp"
#include "loader/log.hpp"
#include "loader/status.hpp"
#include "loader/metrics.hpp"
#include "proxy/frame_probe.hpp"
#include "vk/device_policy.h"
#include "vk/wyvern_vk.h"
#include "vk/texture_format.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cinttypes>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>
#ifdef __ANDROID__
#include <EGL/egl.h>
#include <android/native_window.h>
#include <jni.h>
#include "boost/render_scale.hpp"
#include "boost/render_scale_math.hpp"
#include <dlfcn.h>
#endif

struct ANativeWindow;

namespace wyvern::adapter {
namespace {

namespace rd = wyvern::abi::rd_1_26_70;

// Shared 70.3/71.1 fields. Reference VAs here are from 70.3.
// - bgfx::g_platformData @ 0x143c9520: +0x00 ndt (0x135d3fac), +0x08 nwh ANativeWindow* (0x135d3f64, 0x135d534c)
// - bgfx::g_caps         @ 0x143c7670: +0x238 supported, +0x240 vendorId, +0x470 flags,
//                                      +0x1548 maxTextureSize, +0x154c maxTextureLayers,
//                                      +0x1558 maxFBAttachments, +0x1564 maxDrawCalls,
//                                      +0x1578 maxVertexStreams, +0x15b0 formats[93]
constexpr uintptr_t kPlatformNwhOffset = 0x08ULL;
constexpr uint32_t  kGameCapsFormats   = 93u;

constexpr uint64_t kAdapterMagic = 0x5759564144415054ULL;  // "WYVADAPT"
constexpr int64_t  kStatsPeriodNs = 1'000'000'000LL;

static_assert(sizeof(rd::Memory) == sizeof(bgfx::Memory));
static_assert(offsetof(rd::Memory, data) == offsetof(bgfx::Memory, data));
static_assert(offsetof(rd::Memory, size) == offsetof(bgfx::Memory, size));

struct alignas(alignof(void *)) AdapterVtableStorage {
  void *offsetToTop = nullptr;
  void *rtti = nullptr;
  rd::RendererContextVtable slots{};
};

static_assert(offsetof(AdapterVtableStorage, slots) == 2 * sizeof(void *));
static_assert(offsetof(rd::RendererContextVtable, flip) == 7 * sizeof(void *));
static_assert(offsetof(rd::RendererContextVtable, submit) == 51 * sizeof(void *));
static_assert(offsetof(rd::RendererContextVtable, destroyAccelStruct) == 58 * sizeof(void *));

int64_t monotonicNs() noexcept {
  timespec ts{};
#ifdef CLOCK_MONOTONIC_COARSE
  clock_gettime(CLOCK_MONOTONIC_COARSE, &ts);
#else
  clock_gettime(CLOCK_MONOTONIC, &ts);
#endif
  return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000LL + ts.tv_nsec;
}

bgfx::UniformType::Enum toUpstreamUniformType(rd::UniformType t) {
  switch (t) {
    case rd::UniformType::Sampler: return bgfx::UniformType::Sampler;
    case rd::UniformType::Vec4:    return bgfx::UniformType::Vec4;
    case rd::UniformType::Mat3:    return bgfx::UniformType::Mat3;
    case rd::UniformType::Mat4:    return bgfx::UniformType::Mat4;
    case rd::UniformType::End:
    default:                       return bgfx::UniformType::End;
  }
}

const bgfx::Memory *toUpstreamMem(const rd::Memory *m) {
  return reinterpret_cast<const bgfx::Memory *>(m);
}

#ifdef __ANDROID__
using SetRate = int32_t (*)(ANativeWindow *, float, int8_t);
SetRate setRate = nullptr;
float displayHz = 0;

// Like Boost's display probe, fail open if ActivityThread is inaccessible.
// getSupportedRefreshRates limits the candidates to the current resolution.
float readDisplayRate(JNIEnv *env) {
  auto activity = env->FindClass("android/app/ActivityThread");
  if (!activity) return 0;
  auto current = env->GetStaticMethodID(activity, "currentApplication", "()Landroid/app/Application;");
  if (!current) return 0;
  auto app = env->CallStaticObjectMethod(activity, current);
  if (env->ExceptionCheck() || !app) return 0;
  auto context = env->GetObjectClass(app);
  if (!context) return 0;
  auto service = env->GetMethodID(context, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;");
  if (!service) return 0;
  auto name = env->NewStringUTF("window");
  if (!name) return 0;
  auto wm = env->CallObjectMethod(app, service, name);
  if (env->ExceptionCheck() || !wm) return 0;
  auto manager = env->FindClass("android/view/WindowManager");
  if (!manager) return 0;
  auto getDisplay = env->GetMethodID(manager, "getDefaultDisplay", "()Landroid/view/Display;");
  if (!getDisplay) return 0;
  auto display = env->CallObjectMethod(wm, getDisplay);
  if (env->ExceptionCheck() || !display) return 0;
  auto type = env->GetObjectClass(display);
  if (!type) return 0;
  auto getRates = env->GetMethodID(type, "getSupportedRefreshRates", "()[F");
  if (!getRates) return 0;
  auto rates = static_cast<jfloatArray>(env->CallObjectMethod(display, getRates));
  if (env->ExceptionCheck() || !rates) return 0;
  const auto count = env->GetArrayLength(rates);
  float peak = 0;
  for (jsize i = 0; i < count; ++i) {
    float hz = 0;
    env->GetFloatArrayRegion(rates, i, 1, &hz);
    if (env->ExceptionCheck()) return 0;
    if (hz > peak && hz <= 360) peak = hz;
  }
  return peak;
}
#endif

struct LauncherCounter {
#ifdef __ANDROID__
  EGLDisplay dpy = EGL_NO_DISPLAY;
  EGLSurface pb = EGL_NO_SURFACE;
  EGLContext ctx = EGL_NO_CONTEXT;
  bool broken = false;

  void tick();
  void reset() {
    // The default display is shared with the game. Only destroy our objects.
    if (ctx != EGL_NO_CONTEXT) eglDestroyContext(dpy, ctx);
    if (pb != EGL_NO_SURFACE) eglDestroySurface(dpy, pb);
    ctx = EGL_NO_CONTEXT;
    pb = EGL_NO_SURFACE;
    broken = false;
  }
#else
  void tick() {}
  void reset() {}
#endif
};

#ifdef __ANDROID__
// LeviLauncher's FPS HUD counts calls to eglSwapBuffers on a current context whose surface is
// >= 500 px and back-buffered. Vulkan presents never call it, so the HUD read 0 (tester 12-16).
// After each Vulkan present, swap a private 512x512 pbuffer through the (hooked) symbol so the
// HUD counts real presents. Never displace or restore an application context.
void LauncherCounter::tick() {
  using SwapFn = EGLBoolean (*)(EGLDisplay, EGLSurface);
  static SwapFn swap = reinterpret_cast<SwapFn>(dlsym(RTLD_DEFAULT, "eglSwapBuffers"));
  if (broken || !swap || eglGetCurrentContext() != EGL_NO_CONTEXT ||
      eglGetCurrentSurface(EGL_DRAW) != EGL_NO_SURFACE || eglGetCurrentSurface(EGL_READ) != EGL_NO_SURFACE)
    return;
  if (pb == EGL_NO_SURFACE) {
    dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    const EGLint cfgAttr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                              EGL_NONE};
    const EGLint pbAttr[] = {EGL_WIDTH, 512, EGL_HEIGHT, 512, EGL_NONE};
    const EGLint ctxAttr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    EGLConfig cfg{};
    EGLint n = 0;
    if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, nullptr, nullptr) ||
        !eglChooseConfig(dpy, cfgAttr, &cfg, 1, &n) || n < 1 ||
        (pb = eglCreatePbufferSurface(dpy, cfg, pbAttr)) == EGL_NO_SURFACE ||
        (ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctxAttr)) == EGL_NO_CONTEXT) {
      broken = true;
      wyvern::logWarn("vk-adapter: launcher FPS counter feed unavailable (EGL 0x%x)", eglGetError());
      return;
    }
    wyvern::logInfo("vk-adapter: feeding launcher FPS counter from Vulkan presents");
  }
  if (!eglMakeCurrent(dpy, pb, pb, ctx)) {
    broken = true;
    wyvern::logWarn("vk-adapter: launcher FPS pbuffer unavailable");
    return;
  }
  const bool swapped = swap(dpy, pb);
  if (!eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT) || !swapped) {
    broken = true;
    wyvern::logWarn("vk-adapter: disabling launcher FPS feed after EGL error");
  }
}
#endif

struct VulkanAdapterObject {
  // MUST be at offset 0: RenderDragon dispatches virtual calls via *(vptr + slot*8).
  const rd::RendererContextVtable *vptr = nullptr;
  uint64_t magic = kAdapterMagic;

  uintptr_t gameBase = 0;
  const wyvern::Build *build = nullptr;
  mutable bool platformNwhVerified = false;
#ifdef __ANDROID__
  ANativeWindow *rateWindow = nullptr;
  bool rateApplied = false;
  void requestDisplayRate() {
    if (!setRate || displayHz <= 60) return;
    auto *window = wyvern_vk_window(vk);
    if (!window || window == rateWindow) return;
    rateWindow = window;
    int rc = setRate(window, displayHz, ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_DEFAULT);
    rateApplied = rc == 0;
    logInfo("vk-adapter: requested %.2f Hz, result=%d", displayHz, rc);
  }
#endif
  bool clearOnlyMode = false;
  bool suspended = false;
  bool failed = false;

  FailurePolicy failures;
  std::string lastLoggedError;
  FirstFrameDeadline firstFrame;
  std::filesystem::path dataDir;

  // `what` overrides the backend's last error when the failing step is not a backend call.
  // Transient surface errors recreate the swapchain on the next frame; only device loss or a repeated
  // fatal error ends the Vulkan session and requests GL.
  void recover(const char *what = nullptr, bool deviceLost = false) {
    if (failed) return;
    const char *why = what ? what : wyvern_vk_last_error();
    if (failures.onFailure(why, deviceLost) == FailurePolicy::Action::Retry) {
      wyvern::logWarn("vk-adapter: transient failure (%s), recreating surface and continuing", why);
      detachWindow();
      return;
    }
    failed = true;
    VulkanGuard(dataDir).fail();
    wyvern::logError("vk-adapter: renderer failed (%s); OpenGL is used from now on. Restart Minecraft if the screen "
                     "stays black", why);
    wyvern::logFlush();
  }
  bool loggedUnusedForkSlot[4] = {};

  bgfx::RendererContextI *vk = nullptr;
  LauncherCounter launcher;
  ANativeWindow *lastWindow = nullptr;
  uint32_t lastWidth = 0;
  uint32_t lastHeight = 0;
  // Last size the game asked for. The swapchain may clamp to the surface extent, so compare
  // requests with requests, or a scaled/rotated request recreates the swapchain every frame.
  uint32_t lastReqW = 0;
  uint32_t lastReqH = 0;
  uint32_t loggedSceneW = 0;
  std::string shaderCacheDir;

  ResourceTable resources;
  WalkedFrame walkedFrame;
  std::vector<WyvernViewPass> vkViews;
  std::vector<WyvernDrawCall> vkDraws;
  std::vector<WyvernDrawBinding> vkBindings;

  // 1 Hz telemetry counters.
  int64_t lastStatsNs = 0;
  uint64_t totalFrames = 0;
  uint64_t periodFrames = 0;
  int64_t lastCpuNs = 0;
  uint64_t periodSubmits = 0;
  uint64_t periodOffscreenViews = 0;
  uint64_t periodWalkedDraws = 0;
  uint64_t periodQueryDraws = 0, periodConditionalDraws = 0, periodSkippedItems = 0;
  uint64_t periodExecDraws = 0;

  ANativeWindow *readGameNativeWindow() const {
    if (gameBase == 0) return nullptr;
    uintptr_t rawPtr = 0;
    const void *addr = reinterpret_cast<const void *>(gameBase + build->platformData + kPlatformNwhOffset);
    if (platformNwhVerified) {
      std::memcpy(&rawPtr, addr, sizeof(rawPtr));
    } else {
      if (!safeReadMemory(addr, &rawPtr, sizeof(rawPtr))) {
        return nullptr;
      }
      platformNwhVerified = true;
    }
    if (rawPtr < 0x10000ULL) return nullptr;
    return reinterpret_cast<ANativeWindow *>(rawPtr);
  }

  void detachWindow() {
    launcher.reset();
    if (vk) wyvern_vk_suspend(vk);
    lastWindow = nullptr;
    lastReqW = lastReqH = 0;
#ifdef __ANDROID__
    rateWindow = nullptr;
    rateApplied = false;
#endif
  }

  bool ensureSwapchainAttached(uint32_t reqW, uint32_t reqH) {
    if (!vk || suspended || failed) return false;
    auto *curWin = readGameNativeWindow();
    if (!curWin) {
      if (lastWindow || wyvern_vk_has_swapchain(vk)) detachWindow();
      return false;
    }
    const bool sizeChanged = reqW && reqH && (reqW != lastReqW || reqH != lastReqH);
    if (curWin != lastWindow || sizeChanged || !wyvern_vk_has_swapchain(vk)) {
      if (!wyvern_vk_recreate_swapchain(vk, curWin, reqW, reqH)) {
        recover();
        return false;
      }
      if (!wyvern_vk_has_swapchain(vk)) return false;
      if (curWin != lastWindow) launcher.reset();
      lastWindow = curWin;
      lastReqW = reqW;
      lastReqH = reqH;
      WyvernDeviceInfo info{};
      wyvern_vk_get_device_info(vk, &info);
      lastWidth = info.swapchainWidth;
      lastHeight = info.swapchainHeight;
      wyvern::logInfo("vk-adapter: swapchain ready (%ux%u, win=%p)", lastWidth, lastHeight,
                      static_cast<const void *>(lastWindow));
    }
    return true;
  }

  void populateGameCaps(const WyvernDeviceInfo &info) {
    if (gameBase == 0) return;
    auto *caps = reinterpret_cast<uint8_t *>(gameBase + build->caps);

    // Verify caps memory is readable before writing.
    uint64_t probe = 0;
    if (!safeReadMemory(caps + 0x238, &probe, sizeof(probe))) {
      wyvern::logWarn("vk-adapter: g_caps at %p not readable; skipping caps patch", static_cast<void *>(caps));
      return;
    }

    // Supported flags: GLES 3.1 feature set that RenderDragon expects on Android.
    const uint64_t supported =
        BGFX_CAPS_ALPHA_TO_COVERAGE | (info.independentBlend ? BGFX_CAPS_BLEND_INDEPENDENT : 0) |
        (info.compute ? BGFX_CAPS_COMPUTE : 0) | BGFX_CAPS_FRAGMENT_DEPTH | BGFX_CAPS_INDEX32 |
        BGFX_CAPS_INSTANCING | BGFX_CAPS_TEXTURE_2D_ARRAY | BGFX_CAPS_TEXTURE_3D | BGFX_CAPS_TEXTURE_BLIT |
        BGFX_CAPS_TEXTURE_COMPARE_ALL | BGFX_CAPS_TEXTURE_COMPARE_LEQUAL | BGFX_CAPS_VERTEX_ATTRIB_HALF |
        BGFX_CAPS_VERTEX_ATTRIB_UINT10;
    wyvern::logInfo("vk-adapter: caps supported gl=0x%llx vk=0x%llx", static_cast<unsigned long long>(probe),
                    static_cast<unsigned long long>(supported));
    std::memcpy(caps + 0x238, &supported, sizeof(supported));

    const uint16_t vendorId = static_cast<uint16_t>(info.vendorId & 0xffffu);
    std::memcpy(caps + 0x240, &vendorId, sizeof(vendorId));

    // Both GL factories store 0x0101 at caps+0x470 (factory+0x202c).
    // RenderDragon uses the origin flag when sampling render targets.
    const uint16_t depthOriginFlags = 0x0101u;
    std::memcpy(caps + 0x470, &depthOriginFlags, sizeof(depthOriginFlags));

    const uint32_t maxTexSize = std::clamp<uint32_t>(info.maxImageDimension2D, 2048u, 16384u);
    const uint32_t maxTexLayers = 256u;
    const uint32_t maxFbAtt = std::clamp<uint32_t>(info.maxFramebufferColorAttachments, 1u, 8u);
    const uint32_t maxDrawCalls = 0xffffu;
    const uint32_t maxStreams = 4u;
    std::memcpy(caps + 0x1548, &maxTexSize, sizeof(maxTexSize));
    std::memcpy(caps + 0x154c, &maxTexLayers, sizeof(maxTexLayers));
    std::memcpy(caps + 0x1558, &maxFbAtt, sizeof(maxFbAtt));
    std::memcpy(caps + 0x1564, &maxDrawCalls, sizeof(maxDrawCalls));
    std::memcpy(caps + 0x1578, &maxStreams, sizeof(maxStreams));

    static_assert(sizeof(info.textureCaps) == kGameCapsFormats * sizeof(uint16_t));
    std::memcpy(caps + 0x15b0, info.textureCaps, sizeof(info.textureCaps));
  }

  void maybeLogTelemetry() {
    const int64_t now = monotonicNs();
    if (lastStatsNs == 0) {
      lastStatsNs = now;
      return;
    }
    const int64_t elapsed = now - lastStatsNs;
    if (elapsed < kStatsPeriodNs) return;
    lastStatsNs = now;

    const auto rc = resources.counts();
    const auto drops = wyvern_vk_take_draw_stats(vk);
    // Long fence waits mean the GPU is the limit; cpu (this render thread) close to the frame time means the CPU is.
    timespec ts{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    const int64_t cpuNs = ts.tv_sec * 1'000'000'000LL + ts.tv_nsec;
    const auto perFrame = [&](int64_t ns) { return periodFrames ? ns / 1e6 / static_cast<double>(periodFrames) : 0.0; };
    wyvern::vk::ShaderCacheStats sc{};
    if (vk) wyvern_vk_get_shader_cache_stats(vk, &sc);
    if (metrics::enabled) wyvern::logInfo("measure: %s", metrics::summary(true).c_str());
    wyvern::logInfo(
        "vk-stats (%lldms): mode=%s frames=%llu submits=%llu draws_walked=%llu draws_exec=%llu "
        "res[vb=%zu ib=%zu ssbo=%zu sh=%zu prog=%zu tex=%zu fb=%zu u=%zu] scache[hit=%llu miss=%llu] "
        "empty=%u clipped=%u rejected=%u pink=%u pipeline_failures=%u offscreen_views=%llu "
        "occl_query=%llu occl_cond=%llu walk_skipped=%llu "
        "opt[rp=%u merged=%u sync=%u stg_up=%u def_del=%u desc_hit=%u bind_skip=%u buf_wait=%u buf_stg=%u] mem[allocs=%u/%u] "
        "ms/frame[fence=%.2f acquire=%.2f present=%.2f cpu=%.2f] pipes[new=%u ms=%.1f] thermal=%d",
        static_cast<long long>(elapsed / 1'000'000LL),
        clearOnlyMode ? "vulkan-clear" : "vulkan",
        static_cast<unsigned long long>(periodFrames),
        static_cast<unsigned long long>(periodSubmits),
        static_cast<unsigned long long>(periodWalkedDraws),
        static_cast<unsigned long long>(periodExecDraws),
        rc.vertexBuffers, rc.indexBuffers, rc.storageBuffers, rc.shaders, rc.programs,
        rc.textures, rc.frameBuffers, rc.uniforms,
        static_cast<unsigned long long>(sc.hits), static_cast<unsigned long long>(sc.misses),
        drops.empty, drops.clipped, drops.rejected, drops.pink, drops.pipeline,
        static_cast<unsigned long long>(periodOffscreenViews),
        static_cast<unsigned long long>(periodQueryDraws),
        static_cast<unsigned long long>(periodConditionalDraws),
        static_cast<unsigned long long>(periodSkippedItems),
        drops.renderPasses, drops.passesMerged, drops.syncWaits, drops.stagingUploads,
        drops.deferredDestroys, drops.descCacheHits, drops.bindSkips,
        drops.bufWaits, drops.bufStaged, drops.memAllocs, drops.memAllocLimit,
        perFrame(drops.fenceNs), perFrame(drops.acquireNs), perFrame(drops.presentNs), perFrame(cpuNs - lastCpuNs),
        drops.pipesBuilt, drops.pipeNs / 1e6, boost::thermalStatus());
    lastCpuNs = cpuNs;
    wyvern::logFlush();

    periodFrames = 0;
    periodSubmits = 0;
    periodOffscreenViews = 0;
    periodWalkedDraws = 0;
    periodQueryDraws = periodConditionalDraws = periodSkippedItems = 0;
    periodExecDraws = 0;
  }

  void teardown() {
    launcher.reset();
    if (vk) {
#ifdef __ANDROID__
      auto *window = wyvern_vk_window(vk);
      if (rateApplied && window && window == rateWindow && window == readGameNativeWindow())
        setRate(window, 0, ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_DEFAULT);
#endif
      wyvern_vk_destroy(vk);
      vk = nullptr;
    }
    resources.clear();
    lastWindow = nullptr;
    magic = 0;
  }
};

VulkanAdapterObject *asAdapter(rd::RendererContextI *self) {
  if (!self) return nullptr;
  auto *obj = reinterpret_cast<VulkanAdapterObject *>(self);
  return (obj->magic == kAdapterMagic) ? obj : nullptr;
}

// ===========================================================================
// 59-Slot RenderDragon RendererContextI Implementation
// ===========================================================================

// Slot 0 (+0x000): ~RendererContextI() complete destructor
void slot00_dtorComplete(rd::RendererContextI *self) {
  if (auto *a = asAdapter(self)) a->teardown();
}

// Slot 1 (+0x008): ~RendererContextI() deleting destructor
void slot01_dtorDeleting(rd::RendererContextI *self) {
  if (auto *a = asAdapter(self)) {
    a->teardown();
    delete a;
  }
}

// Slot 2 (+0x010): getRendererType
// Returns OpenGLES (7) so RenderDragon selects Android GLSL ES 310 shaders from .material.bin
// AND RendererShutdownEnd dispatches s_rendererCreator[7].destroy() -> our hook.
rd::RendererType slot02_getRendererType(const rd::RendererContextI *) {
  return rd::RendererType::OpenGLES;
}

// Slot 3 (+0x018) [Fork 1/14]: getShaderVersion -> 310 (GLSL ES 3.10)
uint64_t slot03_getShaderVersion(const rd::RendererContextI *) {
  return 310ULL;
}

// Slot 4 (+0x020) [Fork 2/14]: getMaxShaderVersion -> 310
uint64_t slot04_getMaxShaderVersion(const rd::RendererContextI *) {
  return 310ULL;
}

// Slot 5 (+0x028): getRendererName
const char *slot05_getRendererName(const rd::RendererContextI *) {
  return "OpenGL ES 3.1";
}

// Slot 6 (+0x030): isDeviceRemoved
bool slot06_isDeviceRemoved(rd::RendererContextI *self) {
  auto *a = asAdapter(self);
  if (!a || !a->vk) return true;
  if (a->vk->isDeviceRemoved()) a->recover(nullptr, true);
  return a->failed;
}

// Slot 7 (+0x038): flip -> present swapchain
void slot07_flip(rd::RendererContextI *self) {
  auto *a = asAdapter(self);
  if (!a || !a->vk || a->suspended || a->failed || !wyvern_vk_has_swapchain(a->vk)) return;
  bool presented = false;
  if (!wyvern_vk_present(a->vk, &presented)) {
    a->recover();
    return;
  }
  if (!wyvern_vk_has_swapchain(a->vk)) a->launcher.reset();
  if (!presented) return;
  a->failures.onPresent();
  status::frames.fetch_add(1, std::memory_order_relaxed);
  metrics::present();
  if (wyvern_vk_has_swapchain(a->vk) && a->lastWindow == a->readGameNativeWindow())
    a->launcher.tick();
  ++a->totalFrames;
  ++a->periodFrames;
  if (a->totalFrames == VulkanGuard::kHealthyFrames) VulkanGuard(a->dataDir).healthy();
  a->maybeLogTelemetry();
}

// Slots 8–10 can run before PlatformData is refreshed. Only attach at submit.
void slot08_preDeviceCheck(rd::RendererContextI *) {}

void slot09_suspendContext(rd::RendererContextI *self) {
  if (auto *a = asAdapter(self)) {
    a->suspended = true;
    a->detachWindow();
    wyvern::logInfo("vk-adapter: suspendContext complete");
  }
}

void slot10_resumeContext(rd::RendererContextI *self) {
  if (auto *a = asAdapter(self)) {
    a->suspended = false;
    wyvern::logInfo("vk-adapter: resumeContext waiting for submit");
  }
}

// Slot 11 (+0x058): createIndexBuffer
void slot11_createIndexBuffer(rd::RendererContextI *self, rd::IndexBufferHandle h, const rd::Memory *mem, uint16_t flags) {
  auto *a = asAdapter(self);
  if (!a || !a->vk || !mem) return;
  a->resources.registerIndexBuffer(h.idx, mem->size, flags, false);
  a->vk->createIndexBuffer({h.idx}, toUpstreamMem(mem), flags);
}

// Slot 12 (+0x060): destroyIndexBuffer
void slot12_destroyIndexBuffer(rd::RendererContextI *self, rd::IndexBufferHandle h) {
  auto *a = asAdapter(self);
  if (!a || !a->vk) return;
  a->resources.unregisterIndexBuffer(h.idx);
  a->vk->destroyIndexBuffer({h.idx});
}

// Slot 13 (+0x068): createVertexLayout
void slot13_createVertexLayout(rd::RendererContextI *self, rd::VertexLayoutHandle h, const rd::VertexLayout &layout) {
  auto *a = asAdapter(self);
  if (!a || !a->vk) return;
  a->resources.registerVertexLayout(h.idx, layout);
  const DecodedVertexLayout dec = decodeRdVertexLayout(layout);
  WyvernRdVertexLayout vkLayout{};
  vkLayout.hash = dec.hash;
  vkLayout.stride = dec.stride;
  std::memcpy(vkLayout.offset, dec.offset, sizeof(vkLayout.offset));
  std::memcpy(vkLayout.attributes, dec.attributes, sizeof(vkLayout.attributes));
  wyvern_vk_register_rd_vertex_layout(a->vk, h.idx, vkLayout);
}

// Slot 14 (+0x070): destroyVertexLayout
void slot14_destroyVertexLayout(rd::RendererContextI *self, rd::VertexLayoutHandle h) {
  auto *a = asAdapter(self);
  if (!a || !a->vk) return;
  a->resources.unregisterVertexLayout(h.idx);
  a->vk->destroyVertexLayout({h.idx});
}

// Slot 15 (+0x078): createVertexBuffer
void slot15_createVertexBuffer(rd::RendererContextI *self, rd::VertexBufferHandle h, const rd::Memory *mem,
                               rd::VertexLayoutHandle layout, uint16_t flags) {
  auto *a = asAdapter(self);
  if (!a || !a->vk || !mem) return;
  a->resources.registerVertexBuffer(h.idx, mem->size, layout.idx, flags, false);
  a->vk->createVertexBuffer({h.idx}, toUpstreamMem(mem), {layout.idx}, flags);
}

// Slot 16 (+0x080): destroyVertexBuffer
void slot16_destroyVertexBuffer(rd::RendererContextI *self, rd::VertexBufferHandle h) {
  auto *a = asAdapter(self);
  if (!a || !a->vk) return;
  a->resources.unregisterVertexBuffer(h.idx);
  a->vk->destroyVertexBuffer({h.idx});
}

// Slot 17 (+0x088): createDynamicIndexBuffer
void slot17_createDynamicIndexBuffer(rd::RendererContextI *self, rd::IndexBufferHandle h, uint32_t size, uint16_t flags) {
  auto *a = asAdapter(self);
  if (!a || !a->vk) return;
  a->resources.registerIndexBuffer(h.idx, size, flags, true);
  a->vk->createDynamicIndexBuffer({h.idx}, size, flags);
}

// Slot 18 (+0x090): updateDynamicIndexBuffer
void slot18_updateDynamicIndexBuffer(rd::RendererContextI *self, rd::IndexBufferHandle h, uint32_t offset, uint32_t size,
                                     const rd::Memory *mem) {
  auto *a = asAdapter(self);
  if (!a || !a->vk || !mem) return;
  a->vk->updateDynamicIndexBuffer({h.idx}, offset, size, toUpstreamMem(mem));
}

// Slot 19 (+0x098): destroyDynamicIndexBuffer
void slot19_destroyDynamicIndexBuffer(rd::RendererContextI *self, rd::IndexBufferHandle h) {
  auto *a = asAdapter(self);
  if (!a || !a->vk) return;
  a->resources.unregisterIndexBuffer(h.idx);
  a->vk->destroyDynamicIndexBuffer({h.idx});
}

// Slot 20 (+0x0a0): createDynamicVertexBuffer
void slot20_createDynamicVertexBuffer(rd::RendererContextI *self, rd::VertexBufferHandle h, uint32_t size, uint16_t flags) {
  auto *a = asAdapter(self);
  if (!a || !a->vk) return;
  a->resources.registerVertexBuffer(h.idx, size, rd::kInvalidHandle, flags, true);
  a->vk->createDynamicVertexBuffer({h.idx}, size, flags);
}

// Slot 21 (+0x0a8): updateDynamicVertexBuffer
void slot21_updateDynamicVertexBuffer(rd::RendererContextI *self, rd::VertexBufferHandle h, uint32_t offset, uint32_t size,
                                      const rd::Memory *mem) {
  auto *a = asAdapter(self);
  if (!a || !a->vk || !mem) return;
  a->vk->updateDynamicVertexBuffer({h.idx}, offset, size, toUpstreamMem(mem));
}

// Slot 22 (+0x0b0): destroyDynamicVertexBuffer
void slot22_destroyDynamicVertexBuffer(rd::RendererContextI *self, rd::VertexBufferHandle h) {
  auto *a = asAdapter(self);
  if (!a || !a->vk) return;
  a->resources.unregisterVertexBuffer(h.idx);
  a->vk->destroyDynamicVertexBuffer({h.idx});
}

// Slot 23 (+0x0b8): createShader
void slot23_createShader(rd::RendererContextI *self, rd::ShaderHandle h, const rd::Memory *mem) {
  auto *a = asAdapter(self);
  if (!a || !a->vk || !mem) return;
  a->resources.registerShader(h.idx);
  if (!a->clearOnlyMode) {
    a->vk->createShader({h.idx}, toUpstreamMem(mem));
  }
}

// Slot 24 (+0x0c0): destroyShader
void slot24_destroyShader(rd::RendererContextI *self, rd::ShaderHandle h) {
  auto *a = asAdapter(self);
  if (!a || !a->vk) return;
  a->resources.unregisterShader(h.idx);
  a->vk->destroyShader({h.idx});
}

// Slot 25 (+0x0c8): createProgram
void slot25_createProgram(rd::RendererContextI *self, rd::ProgramHandle h, rd::ShaderHandle vsh, rd::ShaderHandle fsh) {
  auto *a = asAdapter(self);
  if (!a || !a->vk) return;
  a->resources.registerProgram(h.idx, vsh.idx, fsh.idx);
  if (!a->clearOnlyMode) {
    a->vk->createProgram({h.idx}, {vsh.idx}, {fsh.idx});
  }
}

// Slot 26 (+0x0d0): destroyProgram
void slot26_destroyProgram(rd::RendererContextI *self, rd::ProgramHandle h) {
  auto *a = asAdapter(self);
  if (!a || !a->vk) return;
  a->resources.unregisterProgram(h.idx);
  a->vk->destroyProgram({h.idx});
}

// Slot 27 (+0x0d8): createTexture (fork uses 32-bit flags + external ptr)
void *slot27_createTexture(rd::RendererContextI *self, rd::TextureHandle h, const rd::Memory *mem,
                           uint32_t flags, uint8_t skip, const void * /*external*/) {
  auto *a = asAdapter(self);
  if (!a || !a->vk) return nullptr;
  a->resources.registerTexture(h.idx, flags);
  if (a->clearOnlyMode) return nullptr;
  return a->vk->createTexture({h.idx}, toUpstreamMem(mem), static_cast<uint64_t>(flags), skip);
}

// Slot 28 (+0x0e0): updateTextureBegin
void slot28_updateTextureBegin(rd::RendererContextI *self, rd::TextureHandle h, uint8_t side, uint8_t mip) {
  auto *a = asAdapter(self);
  if (!a || !a->vk || a->clearOnlyMode) return;
  a->vk->updateTextureBegin({h.idx}, side, mip);
}

// Slot 29 (+0x0e8): updateTexture
void slot29_updateTexture(rd::RendererContextI *self, rd::TextureHandle h, uint8_t side, uint8_t mip,
                          const rd::Rect &rect, uint16_t z, uint16_t depth, uint16_t pitch, const rd::Memory *mem) {
  auto *a = asAdapter(self);
  if (!a || !a->vk || a->clearOnlyMode || !mem) return;
  bgfx::Rect upRect(rect.x, rect.y, rect.width, rect.height);
  a->vk->updateTexture({h.idx}, side, mip, upRect, z, depth, pitch, toUpstreamMem(mem));
}

// Slot 30 (+0x0f0): updateTextureEnd
void slot30_updateTextureEnd(rd::RendererContextI *self) {
  auto *a = asAdapter(self);
  if (!a || !a->vk || a->clearOnlyMode) return;
  a->vk->updateTextureEnd();
}

// Slot 31 (+0x0f8): readTexture
void slot31_readTexture(rd::RendererContextI *self, rd::TextureHandle h, void *data, uint8_t mip) {
  auto *a = asAdapter(self);
  if (!a || !a->vk) return;
  a->vk->readTexture({h.idx}, data, mip);
}

// Slot 32 (+0x100): resizeTexture
void slot32_resizeTexture(rd::RendererContextI *self, rd::TextureHandle h, uint16_t width, uint16_t height,
                          uint8_t numMips, uint16_t numLayers) {
  auto *a = asAdapter(self);
  if (!a || !a->vk || a->clearOnlyMode) return;
  a->vk->resizeTexture({h.idx}, width, height, numMips, numLayers);
}

// Slot 33 (+0x108): overrideInternal (fork adds bool externalOes)
void slot33_overrideInternal(rd::RendererContextI *self, rd::TextureHandle h, uintptr_t ptr, bool externalOes) {
  auto *a = asAdapter(self);
  if (!a || !a->vk) return;
  a->resources.overrideTextureInternal(h.idx, ptr, externalOes);
  a->vk->overrideInternal({h.idx}, ptr);
}

// Slot 34 (+0x110): getInternal
uintptr_t slot34_getInternal(rd::RendererContextI *self, rd::TextureHandle h) {
  auto *a = asAdapter(self);
  if (!a || !a->vk) return 0;
  return a->vk->getInternal({h.idx});
}

// Slot 35 (+0x118): destroyTexture
void slot35_destroyTexture(rd::RendererContextI *self, rd::TextureHandle h) {
  auto *a = asAdapter(self);
  if (!a || !a->vk) return;
  a->resources.unregisterTexture(h.idx);
  a->vk->destroyTexture({h.idx});
}

// Slot 36 (+0x120) [Fork 6/14]: createTextureFromExternal
void slot36_createTextureFromExternal(rd::RendererContextI *self, rd::TextureHandle h, uint32_t flags,
                                      const void *res, const void * /*aux*/) {
  auto *a = asAdapter(self);
  if (!a) return;
  uintptr_t ptr = 0;
  if (res) {
    uint32_t id = 0;
    std::memcpy(&id, res, sizeof(id));
    ptr = id;
  }
  a->resources.registerTexture(h.idx, flags, /*external=*/true, ptr, false);
  if (a->vk) a->vk->overrideInternal({h.idx}, ptr);
}

// Slot 37 (+0x128) [Fork 7/14]: createStorageBuffer
void slot37_createStorageBuffer(rd::RendererContextI *self, rd::StorageBufferHandle h,
                                uint32_t size, uint32_t stride, uint16_t flags) {
  auto *a = asAdapter(self);
  if (!a || !a->vk) return;
  a->resources.registerStorageBuffer(h.idx, size, stride, flags);
  wyvern_vk_create_storage_buffer(a->vk, h.idx, size, stride, flags);
}

// Slot 38 (+0x130) [Fork 8/14]: updateStorageBuffer
void slot38_updateStorageBuffer(rd::RendererContextI *self, rd::StorageBufferHandle h,
                                uint32_t offset, const rd::Memory *mem) {
  auto *a = asAdapter(self);
  if (!a || !a->vk || !mem) return;
  wyvern_vk_update_storage_buffer(a->vk, h.idx, offset, mem->data, mem->size);
}

// Slot 39 (+0x138) [Fork 9/14]: destroyStorageBuffer
void slot39_destroyStorageBuffer(rd::RendererContextI *self, rd::StorageBufferHandle h) {
  auto *a = asAdapter(self);
  if (!a || !a->vk) return;
  a->resources.unregisterStorageBuffer(h.idx);
  wyvern_vk_destroy_storage_buffer(a->vk, h.idx);
}

// Slot 40 (+0x140): createFrameBuffer (attachments)
void slot40_createFrameBufferAttach(rd::RendererContextI *self, rd::FrameBufferHandle h,
                                    uint8_t num, const rd::Attachment *att) {
  auto *a = asAdapter(self);
  if (!a || !a->vk) return;
  a->resources.registerFrameBuffer(h.idx, num, false);
  if (a->clearOnlyMode || !att || num == 0 || num > 9) return;
  std::vector<bgfx::Attachment> up(num);
  for (uint8_t i = 0; i < num; ++i) {
    up[i].handle = {att[i].handle.idx};
    up[i].mip = att[i].mip;
    up[i].layer = att[i].layer;
    up[i].access = bgfx::Access::Write;
    up[i].resolve = BGFX_RESOLVE_AUTO_GEN_MIPS;
  }
  a->vk->createFrameBuffer({h.idx}, num, up.data());
}

// Slot 41 (+0x148): createFrameBuffer (window)
void slot41_createFrameBufferWindow(rd::RendererContextI *self, rd::FrameBufferHandle h, void *nwh,
                                    uint16_t width, uint16_t height, uint32_t /*depthFormat*/) {
  auto *a = asAdapter(self);
  if (!a || !a->vk) return;
  // Slot 41 declares a window target. It must never replace the game surface
  // or reattach a suspended swapchain from the resource command stream.
  a->resources.registerFrameBuffer(h.idx, 0, true, width, height, nwh);
  if (nwh != a->readGameNativeWindow())
    wyvern::logWarn("vk-adapter: skipping secondary window framebuffer %u", unsigned(h.idx));
}

// Slot 42 (+0x150): destroyFrameBuffer
void slot42_destroyFrameBuffer(rd::RendererContextI *self, rd::FrameBufferHandle h) {
  auto *a = asAdapter(self);
  if (!a || !a->vk) return;
  a->resources.unregisterFrameBuffer(h.idx);
  a->vk->destroyFrameBuffer({h.idx});
}

// Slot 43 (+0x158): createUniform
void slot43_createUniform(rd::RendererContextI *self, rd::UniformHandle h, rd::UniformType type,
                          uint16_t num, const char *name) {
  auto *a = asAdapter(self);
  if (!a || !a->vk) return;
  a->resources.registerUniform(h.idx, type, num, name);
  a->vk->createUniform({h.idx}, toUpstreamUniformType(type), num, name);
}

// Slot 44 (+0x160): destroyUniform
void slot44_destroyUniform(rd::RendererContextI *self, rd::UniformHandle h) {
  auto *a = asAdapter(self);
  if (!a || !a->vk) return;
  a->resources.unregisterUniform(h.idx);
  a->vk->destroyUniform({h.idx});
}

// Slot 45 (+0x168): requestScreenShot
void slot45_requestScreenShot(rd::RendererContextI *self, rd::FrameBufferHandle h, const char *filePath) {
  auto *a = asAdapter(self);
  if (!a || !a->vk) return;
  a->vk->requestScreenShot({h.idx}, filePath);
}

// Slot 46 (+0x170): updateViewName
void slot46_updateViewName(rd::RendererContextI *self, uint16_t viewId, const char *name) {
  auto *a = asAdapter(self);
  if (!a) return;
  a->resources.setViewName(viewId, name);
  if (a->vk) a->vk->updateViewName(viewId, name);
}

// Slot 47 (+0x178): updateUniform (fork adds void* cmdCtx in x1)
void slot47_updateUniform(rd::RendererContextI *self, void * /*cmdCtx*/, uint16_t loc,
                          const void *data, uint32_t size) {
  auto *a = asAdapter(self);
  if (!a || !a->vk) return;
  a->vk->updateUniform(loc, data, size);
}

// Slot 48 (+0x180): setMarker (fork adds void* cmdCtx in x1)
void slot48_setMarker(rd::RendererContextI *self, void * /*cmdCtx*/, const char *marker, uint16_t len) {
  auto *a = asAdapter(self);
  if (!a || !a->vk) return;
  a->vk->setMarker(marker, len);
}

// Slot 49 (+0x188): invalidateOcclusionQuery
void slot49_invalidateOcclusionQuery(rd::RendererContextI *self, rd::OcclusionQueryHandle h) {
  auto *a = asAdapter(self);
  if (!a || !a->vk) return;
  a->vk->invalidateOcclusionQuery({h.idx});
}

// Slot 50 (+0x190): setName
void slot50_setName(rd::RendererContextI *self, rd::TypedHandle handle, const char *name) {
  auto *a = asAdapter(self);
  if (!a || !a->vk || !name) return;
  bgfx::Handle up{};
  up.type = handle.type;
  up.idx = handle.idx;
  a->vk->setName(up, name, static_cast<uint16_t>(std::strlen(name)));
}

// Slot 51 (+0x198): submit -> walk Frame and drive Vulkan backend
void slot51_submit(rd::RendererContextI *self, rd::Frame *render, rd::ClearQuad &, rd::TextVideoMemBlitter &) {
  auto *a = asAdapter(self);
  if (!a || !a->vk || a->suspended) return;

  metrics::Submit timing;
  ++a->periodSubmits;

  uint32_t reqW = 0;
  uint32_t reqH = 0;
  if (render) {
    if (render->resolution.width > 0 && render->resolution.height > 0) {
      reqW = render->resolution.width;
      reqH = render->resolution.height;
    }
  }
  if (!a->totalFrames && !a->failed && a->readGameNativeWindow() && a->firstFrame.expired(monotonicNs()))
    a->recover("no frame shown 10 s after start", true);
  if (!a->ensureSwapchainAttached(reqW, reqH)) return;

#ifdef __ANDROID__
  a->requestDisplayRate();
#endif
  // Debug mode "vulkan-clear": animate a distinct Wyvern teal/cobalt clear & present.
  if (a->clearOnlyMode || !render) {
    const float phase = 0.5f + 0.5f * std::sin(static_cast<float>(a->totalFrames) * 0.05f);
    const float clearRgba[4] = {0.06f + 0.08f * phase, 0.30f + 0.18f * phase, 0.58f + 0.18f * phase, 1.0f};
    if (!wyvern_vk_submit_views(a->vk, nullptr, 0, true, clearRgba, nullptr)) a->recover();
    return;
  }

  if (!walkFrame(*render, a->walkedFrame)) {
    a->recover("frame walk failed");
    return;
  }

  // No occlusion queries run on Vulkan, so the game would read -1 (no data) forever and keep
  // query-gated chunks hidden. Report every queried handle visible; bgfx copies these back to
  // the submit frame on swap. shortcut: no real culling, add VK occlusion queries if perf needs it.
  for (const auto &d : a->walkedFrame.draws)
    if (!d.compute && d.occlusionQuery < rd::kMaxViews) render->occlusion[d.occlusionQuery] = 1 << 16;
  a->periodQueryDraws += a->walkedFrame.occlusionQueryDraws;
  a->periodConditionalDraws += a->walkedFrame.conditionalDraws;
  a->periodSkippedItems += a->walkedFrame.skippedItems;

  // Upload transient index/vertex buffers before recording draws.
  const auto &frame = a->walkedFrame;
  if ((frame.hasTransientIb && !wyvern_vk_upload_transient(a->vk, true, frame.transientIbHandle,
                                                            frame.transientIbData, frame.transientIbSize)) ||
      (frame.hasTransientVb && !wyvern_vk_upload_transient(a->vk, false, frame.transientVbHandle,
                                                            frame.transientVbData, frame.transientVbSize))) {
    a->recover();
    return;
  }

  // Build backend draw/view lists and replay per-draw UniformBuffer updates.
  a->vkBindings.clear();
  a->vkBindings.reserve(a->walkedFrame.bindings.size());
  for (const auto &b : a->walkedFrame.bindings) {
    a->vkBindings.push_back(
        WyvernDrawBinding{b.stage, b.type, b.handle, b.flags, b.stageBitmask, b.format, b.access, b.mip});
  }

  a->vkDraws.clear();
  a->vkDraws.reserve(a->walkedFrame.draws.size());
  for (const auto &d : a->walkedFrame.draws) {
    auto &dc = a->vkDraws.emplace_back();
    dc.compute = d.compute;
    std::copy_n(d.groups, 3, dc.groups);
    dc.indirectBuffer = d.indirectBuffer;
    dc.startIndirect = d.startIndirect;
    dc.numIndirect = d.numIndirect;
    if (render->uniformBuffer && d.uniformBegin < d.uniformEnd) {
      dc.uniformStream = render->uniformBuffer[d.uniformIdx];
      dc.uniformBegin = d.uniformBegin;
      dc.uniformEnd = d.uniformEnd;
      dc.applyUniforms = [](bgfx::RendererContextI *vk, const WyvernDrawCall &call) {
        auto *ub = static_cast<const rd::UniformBufferHeader *>(call.uniformStream);
        forEachUniformOp(ub, call.uniformBegin, call.uniformEnd, [&](const DecodedUniformOp &op) {
          if (!op.isMarker && op.data && op.byteSize) vk->updateUniform(op.handle, op.data, op.byteSize);
        });
      };
    }
    dc.program = d.program;
    dc.instanceBuffer = d.instanceBuffer;
    dc.instanceStride = d.instanceStride;
    dc.instanceOffset = d.instanceOffset;
    dc.depthBias = d.depthBias;
    dc.biasSlope = d.biasSlope;
    dc.biasClamp = d.biasClamp;
    dc.stateFlags = d.stateFlags;
    dc.stencil = d.stencil;
    dc.rgba = d.rgba;
    std::memcpy(dc.scissor, d.scissor, sizeof(dc.scissor));
    dc.hasScissor = d.hasScissor;
    std::memcpy(dc.model, d.model, sizeof(dc.model));
    dc.startIndex = d.startIndex;
    dc.numIndices = d.numIndices;
    dc.indexSize = d.indexSize;
    dc.numVertices = d.numVertices;
    dc.numInstances = d.numInstances;
    dc.indexBuffer = d.indexBuffer;
    dc.streamMask = d.streamMask;
    for (uint32_t s = 0; s < rd::kMaxVertexStreams; ++s) {
      dc.streams[s] = {d.streams[s].startVertex, d.streams[s].vertexBuffer, d.streams[s].layoutHandle};
    }
    dc.bindings = d.bindingCount ? (a->vkBindings.data() + d.bindingOffset) : nullptr;
    dc.numBindings = d.bindingCount;
  }

  a->vkViews.clear();
  a->vkViews.reserve(a->walkedFrame.views.size());
  for (const auto &v : a->walkedFrame.views) {
    uint16_t resolvedFbh = v.fbh;
    if (v.fbh != rd::kInvalidHandle) {
      if (const auto *fb = a->resources.findFrameBuffer(v.fbh); fb && fb->isWindow) {
        if (fb->nativeWindow != a->lastWindow) continue;
        resolvedFbh = rd::kInvalidHandle;
      }
    }
    auto &vp = a->vkViews.emplace_back();
    vp.srgbBackbuffer = (a->walkedFrame.resetFlags & BGFX_RESET_SRGB_BACKBUFFER) != 0;
    vp.viewId = v.viewId;
    vp.fbh = resolvedFbh;
    vp.blits = v.blitCount ? a->walkedFrame.blits.data() + v.blitOffset : nullptr;
    vp.numBlits = v.blitCount;
    std::memcpy(vp.rect, v.rect, sizeof(vp.rect));
    std::copy_n(v.scissor, 4, vp.scissor);
    vp.clearMask = v.clearMask;
    std::memcpy(vp.palette, v.palette, sizeof(vp.palette));
    vp.clearFlags = v.clearFlags;
    std::memcpy(vp.clearColor, v.clearColor, sizeof(vp.clearColor));
    vp.clearDepth = v.clearDepth;
    vp.clearStencil = v.clearStencil;
    std::memcpy(vp.viewMat, v.viewMat, sizeof(vp.viewMat));
    std::memcpy(vp.projMat, v.projMat, sizeof(vp.projMat));
    if (vp.fbh != rd::kInvalidHandle) {
      ++a->periodOffscreenViews;
    } else if (reqW != a->lastWidth || reqH != a->lastHeight) {
      auto scale = [&](uint16_t rect[4]) {
        scaleBackbufferRect(rect, reqW, reqH, a->lastWidth, a->lastHeight);
      };
      scale(vp.rect);
      scale(vp.scissor);
      for (uint32_t i = 0; i < v.drawCount; ++i) {
        auto &draw = a->vkDraws[v.drawOffset + i];
        if (draw.hasScissor) scale(draw.scissor);
      }
    }
    vp.draws = v.drawCount ? (a->vkDraws.data() + v.drawOffset) : nullptr;
    vp.numDraws = v.drawCount;
  }

  const float fallback[4] = {0.06f, 0.09f, 0.14f, 1.0f};
  uint32_t execDraws = 0;
  // Only the world is scaled, inside the backend. Views stay in the game's native layout.
  uint32_t sceneWidth = 0, sceneHeight = 0;
#ifdef __ANDROID__
  if (const int scale = boost::renderScaleActivePercent(); scale < 100) {
    const auto size = boost::computeScaledDimensions(a->lastWidth, a->lastHeight, scale);
    if (size.valid) {
      sceneWidth = size.width;
      sceneHeight = size.height;
    }
  }
  if (sceneWidth != a->loggedSceneW) {
    a->loggedSceneW = sceneWidth;
    wyvern::logInfo("vk-adapter: render scale world=%ux%u screen=%ux%u (0x0 = native)", sceneWidth, sceneHeight,
                    a->lastWidth, a->lastHeight);
  }
#endif
  if (!wyvern_vk_submit_views(a->vk, a->vkViews.data(), static_cast<uint32_t>(a->vkViews.size()),
                              /*clearOnly=*/false, fallback, &execDraws, sceneWidth, sceneHeight))
    a->recover();
  // Skipped draws and resources only reach logcat; testers send wyvern.log.
  if (const char *err = wyvern_vk_last_error(); err && a->lastLoggedError != err) {
    a->lastLoggedError = err;
    if (*err) wyvern::logWarn("vk-adapter: %s", err);
  }
  a->periodWalkedDraws += a->walkedFrame.drawItems;
  a->periodExecDraws += execDraws;
}

// Slot 52 (+0x1a0): blitSetup (debug font overlay; safe no-op)
void slot52_blitSetup(rd::RendererContextI *, rd::TextVideoMemBlitter &) {}

// Slot 53 (+0x1a8): blitRender (debug font overlay; safe no-op)
void slot53_blitRender(rd::RendererContextI *, rd::TextVideoMemBlitter &, uint32_t) {}

// Slot 54 (+0x1b0) [Fork 10/14]: postFlipFlush -> periodic telemetry flush
void slot54_postFlipFlush(rd::RendererContextI *self) {
  if (auto *a = asAdapter(self)) {
    a->maybeLogTelemetry();
  }
}

// Slot 55 (+0x1b8) [Fork 11/14]: copyOrSkinVertexBuffer -> safe documented no-op (unused on Android GLES)
void slot55_copyOrSkinVertexBuffer(rd::RendererContextI *self, rd::VertexBufferHandle, uint32_t,
                                   rd::VertexBufferHandle, uint32_t, uint16_t, uint32_t, uint64_t,
                                   const rd::StringView &) {
  if (auto *a = asAdapter(self); a && !a->loggedUnusedForkSlot[0]) {
    a->loggedUnusedForkSlot[0] = true;
    wyvern::logInfo("vk-adapter: slot 55 (copyOrSkinVertexBuffer) called -> safe no-op");
  }
}

// Slot 56 (+0x1c0) [Fork 12/14]: createBottomLevelAS -> safe documented no-op (RTX BLAS unsupported on mobile)
void slot56_createBottomLevelAS(rd::RendererContextI *self, rd::AccelStructHandle, rd::VertexBufferHandle,
                                rd::VertexLayoutHandle, uint32_t, uint32_t, rd::IndexBufferHandle, uint32_t,
                                uint32_t, uint16_t, uint16_t) {
  if (auto *a = asAdapter(self); a && !a->loggedUnusedForkSlot[1]) {
    a->loggedUnusedForkSlot[1] = true;
    wyvern::logInfo("vk-adapter: slot 56 (createBottomLevelAS) called -> safe no-op (mobile Vulkan 1.1)");
  }
}

// Slot 57 (+0x1c8) [Fork 13/14]: createOrUpdateTopLevelAS -> safe documented no-op (RTX TLAS unsupported on mobile)
void slot57_createOrUpdateTopLevelAS(rd::RendererContextI *self, rd::AccelStructHandle, uint32_t, const rd::Memory *) {
  if (auto *a = asAdapter(self); a && !a->loggedUnusedForkSlot[2]) {
    a->loggedUnusedForkSlot[2] = true;
    wyvern::logInfo("vk-adapter: slot 57 (createOrUpdateTopLevelAS) called -> safe no-op (mobile Vulkan 1.1)");
  }
}

// Slot 58 (+0x1d0) [Fork 14/14]: destroyAccelStruct -> safe documented no-op (RTX AS destroy)
void slot58_destroyAccelStruct(rd::RendererContextI *self, rd::AccelStructHandle) {
  if (auto *a = asAdapter(self); a && !a->loggedUnusedForkSlot[3]) {
    a->loggedUnusedForkSlot[3] = true;
    wyvern::logInfo("vk-adapter: slot 58 (destroyAccelStruct) called -> safe no-op");
  }
}

const AdapterVtableStorage kAdapterVtable = {
    .offsetToTop = nullptr,
    .rtti = nullptr,
    .slots = {
        &slot00_dtorComplete,
        &slot01_dtorDeleting,
        &slot02_getRendererType,
        &slot03_getShaderVersion,
        &slot04_getMaxShaderVersion,
        &slot05_getRendererName,
        &slot06_isDeviceRemoved,
        &slot07_flip,
        &slot08_preDeviceCheck,
        &slot09_suspendContext,
        &slot10_resumeContext,
        &slot11_createIndexBuffer,
        &slot12_destroyIndexBuffer,
        &slot13_createVertexLayout,
        &slot14_destroyVertexLayout,
        &slot15_createVertexBuffer,
        &slot16_destroyVertexBuffer,
        &slot17_createDynamicIndexBuffer,
        &slot18_updateDynamicIndexBuffer,
        &slot19_destroyDynamicIndexBuffer,
        &slot20_createDynamicVertexBuffer,
        &slot21_updateDynamicVertexBuffer,
        &slot22_destroyDynamicVertexBuffer,
        &slot23_createShader,
        &slot24_destroyShader,
        &slot25_createProgram,
        &slot26_destroyProgram,
        &slot27_createTexture,
        &slot28_updateTextureBegin,
        &slot29_updateTexture,
        &slot30_updateTextureEnd,
        &slot31_readTexture,
        &slot32_resizeTexture,
        &slot33_overrideInternal,
        &slot34_getInternal,
        &slot35_destroyTexture,
        &slot36_createTextureFromExternal,
        &slot37_createStorageBuffer,
        &slot38_updateStorageBuffer,
        &slot39_destroyStorageBuffer,
        &slot40_createFrameBufferAttach,
        &slot41_createFrameBufferWindow,
        &slot42_destroyFrameBuffer,
        &slot43_createUniform,
        &slot44_destroyUniform,
        &slot45_requestScreenShot,
        &slot46_updateViewName,
        &slot47_updateUniform,
        &slot48_setMarker,
        &slot49_invalidateOcclusionQuery,
        &slot50_setName,
        &slot51_submit,
        &slot52_blitSetup,
        &slot53_blitRender,
        &slot54_postFlipFlush,
        &slot55_copyOrSkinVertexBuffer,
        &slot56_createBottomLevelAS,
        &slot57_createOrUpdateTopLevelAS,
        &slot58_destroyAccelStruct,
    },
};

}  // namespace

void probeDisplayRate(void *javaVm) {
#ifdef __ANDROID__
  displayHz = 0;
  setRate = reinterpret_cast<SetRate>(dlsym(RTLD_DEFAULT, "ANativeWindow_setFrameRate"));
  auto *vm = static_cast<JavaVM *>(javaVm);
  if (!setRate || !vm) return;
  JNIEnv *env = nullptr;
  const auto status = vm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6);
  if (status == JNI_EDETACHED && vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return;
  if (env && !env->ExceptionCheck()) {
    if (env->PushLocalFrame(16) == JNI_OK) {
      displayHz = readDisplayRate(env);
      env->PopLocalFrame(nullptr);
    }
    if (env->ExceptionCheck()) env->ExceptionClear();
  }
  if (status == JNI_EDETACHED) vm->DetachCurrentThread();
#else
  (void)javaVm;
#endif
}

void *createVulkanAdapter(const Targets &targets,
                          const Config &config,
                          const std::filesystem::path &dataDir,
                          const void * /*initArg*/) {
  auto adapter = std::make_unique<VulkanAdapterObject>();
  adapter->vptr = &kAdapterVtable.slots;
  adapter->gameBase = targets.base;
  adapter->build = targets.build;
  adapter->clearOnlyMode = (config.renderer == RendererMode::VulkanClear);
  adapter->dataDir = dataDir;

  if (!dataDir.empty()) {
    std::error_code ec;
    const auto cacheDir = dataDir / "shader_cache";
    std::filesystem::create_directories(cacheDir, ec);
    adapter->shaderCacheDir = cacheDir.string();
  }

  ANativeWindow *initialWindow = adapter->readGameNativeWindow();
  // No window now = swapchain can't be proven at factory time; once we return the adapter there is
  // no way back to GL, so a late swapchain failure would black-screen. Fall back to GL instead.
  if (!initialWindow) {
    wyvern::logError("vk-adapter: falling back to GL: g_platformData.nwh is null at factory time (no window to prove a swapchain)");
    wyvern::logFlush();
    return nullptr;
  }

  WyvernCaps caps{};
  if (metrics::enabled) caps.gpuTime = [](int64_t ns, bool estimate) {
    metrics::gpu(ns, estimate ? metrics::Source::Fence : metrics::Source::Timestamp);
  };
  caps.windowProviderContext = adapter.get();
  caps.readNativeWindow = [](void *ctx) -> ANativeWindow * {
    return ctx ? static_cast<VulkanAdapterObject *>(ctx)->readGameNativeWindow() : nullptr;
  };
  caps.onSurfaceRecovered = [](void *, uint32_t attempt) {
    wyvern::logInfo("vk-adapter: surface lost, recreated (attempt %u)", attempt);
  };
  caps.fpsOverlay = [](uint32_t surfW, uint32_t surfH, WyvernOverlayRect *outBox,
                       WyvernOverlayRect *outSegs, uint32_t maxSegs) -> uint32_t {
    if (!wyvern::fps_overlay::isEnabled() || !outBox || !outSegs || maxSegs == 0) return 0;
    const int w = static_cast<int>(surfW);
    const int h = static_cast<int>(surfH);
    const int fps = wyvern::fps_overlay::sampleCurrentFps();
    const wyvern::fps_overlay::Rect box = wyvern::fps_overlay::backingBox(fps, w, h);
    if (box.w <= 0 || box.h <= 0) return 0;
    const auto segs = wyvern::fps_overlay::segments(fps, w, h);
    if (segs.empty()) return 0;
    *outBox = WyvernOverlayRect{box.x, box.y, box.w, box.h};
    const uint32_t n = static_cast<uint32_t>(std::min<size_t>(segs.size(), maxSegs));
    for (uint32_t i = 0; i < n; ++i) {
      outSegs[i] = WyvernOverlayRect{segs[i].x, segs[i].y, segs[i].w, segs[i].h};
    }
    return n;
  };
  caps.allowLateSurface = true;
  caps.bottomLeftRenderTargets = true;
  caps.vsync = !config.uncapFps;
  caps.disableMsaa = false; // Only explicitly requested color RTs can opt in.
  // Existing codecs in the build-ID gated image. bimg's ASTC cases
  // produce a checkerboard, so use the game's separate astc_codec export.
  caps.decoderContext = reinterpret_cast<uintptr_t>(adapter.get());
  caps.decodeRgba = [](uintptr_t context, unsigned id, const uint8_t *data, size_t bytes, unsigned w, unsigned h,
                       uint8_t *out) {
    const auto *owner = reinterpret_cast<const VulkanAdapterObject *>(context);
    if (!owner || !owner->gameBase || id >= 34) return false;
    const auto base = owner->gameBase;
    if (id >= 20) {
      using Astc = bool (*)(const uint8_t *, size_t, size_t, size_t, unsigned, uint8_t *, size_t, size_t);
      auto decode = reinterpret_cast<Astc>(base + owner->build->astc);
      return decode(data, bytes, w, h, wyvern::vk::astcFootprint(id), out, size_t(w) * h * 4, w * 4);
    }
    void *allocator = nullptr;
    if (!safeReadMemory(reinterpret_cast<void *>(base + owner->build->allocator), &allocator, sizeof(allocator)) ||
        !allocator)
      return false;
    using Bimg = void (*)(void *, void *, const void *, unsigned, unsigned, unsigned, unsigned);
    reinterpret_cast<Bimg>(base + owner->build->bimg)(allocator, out, data, w, h, w * 4, id);
    return true;
  };
  caps.maxTier = static_cast<wyvern::vk::WyvernTier>(std::clamp<uint32_t>(config.vulkanMaxTier, 1u, 3u));
  caps.shaderCacheDir = adapter->shaderCacheDir.empty() ? nullptr : adapter->shaderCacheDir.c_str();

  adapter->vk = wyvern_vk_create(initialWindow, &caps);
  if (!adapter->vk) {
    wyvern::logError("vk-adapter: falling back to GL: wyvern_vk_create failed, reason per device: %s",
                     wyvern_vk_last_error());
    VulkanGuard(dataDir).fail();
    wyvern::logFlush();
    return nullptr;
  }

  WyvernDeviceInfo devInfo{};
  WyvernCaps activeCaps{};
  wyvern_vk_get_device_info(adapter->vk, &devInfo);
  wyvern_vk_get_active_caps(adapter->vk, &activeCaps);

  adapter->lastWindow = initialWindow;
  adapter->lastWidth = devInfo.swapchainWidth;
  adapter->lastHeight = devInfo.swapchainHeight;
  adapter->populateGameCaps(devInfo);
  status::setMode(adapter->clearOnlyMode ? RendererMode::VulkanClear : RendererMode::Vulkan,
                  devInfo.deviceName, vk::formatVkVersion(devInfo.apiVersion),
                  static_cast<unsigned>(activeCaps.activeTier));

  wyvern::logInfo(
      "vk-adapter: active (%s) gpu='%s' vendor=0x%04x driver=%s api=%s loader=%s tier=%s "
      "[T1:rp=%d pcache=%d noMsaa=%d | T2:tl=%d descIdx=%d imgless=%d | T3:dynR=%d sync2=%d pushD=%d extDyn=%d] "
      "win=%p swap=%ux%u cache='%s'",
      adapter->clearOnlyMode ? "vulkan-clear" : "vulkan",
      devInfo.deviceName, devInfo.vendorId,
      wyvern::vk::formatDriverVersion(devInfo.driverVersion).c_str(),
      wyvern::vk::formatVkVersion(devInfo.apiVersion).c_str(),
      wyvern::vk::formatVkVersion(devInfo.loaderApiVersion).c_str(),
      wyvern::vk::wyvernTierName(activeCaps.activeTier),
      activeCaps.useClassicRenderPass ? 1 : 0,
      activeCaps.usePipelineCache ? 1 : 0,
      activeCaps.disableMsaa ? 1 : 0,
      activeCaps.useTimelineSemaphore ? 1 : 0,
      activeCaps.useDescriptorIndexing ? 1 : 0,
      activeCaps.useImagelessFramebuffer ? 1 : 0,
      activeCaps.useDynamicRendering ? 1 : 0,
      activeCaps.useSynchronization2 ? 1 : 0,
      activeCaps.usePushDescriptor ? 1 : 0,
      activeCaps.useExtendedDynamicState ? 1 : 0,
      static_cast<const void *>(initialWindow),
      devInfo.swapchainWidth, devInfo.swapchainHeight,
      adapter->shaderCacheDir.c_str());
  wyvern::logInfo("vk-adapter: gpu quirks for vendor=0x%04x driver=%s: %s", devInfo.vendorId,
                  wyvern::vk::formatDriverVersion(devInfo.driverVersion).c_str(),
                  wyvern::vk::formatGpuQuirks(wyvern::vk::gpuQuirksFor(devInfo.vendorId, devInfo.driverVersion)).c_str());
  wyvern::logFlush();

  return adapter.release();
}

void destroyVulkanAdapter(void *renderer) {
  auto *a = asAdapter(reinterpret_cast<rd::RendererContextI *>(renderer));
  if (!a) return;
  a->teardown();
  delete a;
}

}  // namespace wyvern::adapter

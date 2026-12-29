#include "android_perf.hpp"
#include "../loader/status.hpp"
#include "../loader/metrics.hpp"
#include "../loader/log.hpp"
#include <fstream>

#include "boost_log.hpp"
#include "quality_ladder.hpp"
#include "render_scale.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef __ANDROID__
#include "../loader/fps_overlay.hpp"
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <dirent.h>
#include <dlfcn.h>
#include <jni.h>
#include <pl/memory/Hook.hpp>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#endif

namespace wyvern::boost {
namespace {

#ifdef __ANDROID__

// ---- Dynamically loaded Android NDK C API types (compiles cleanly on API 28, runs up to API 35) ----

struct APerformanceHintManager;
struct APerformanceHintSession;
struct AThermalManager;

using PfnPerfGetManager = APerformanceHintManager *(*)();
using PfnPerfCreateSession = APerformanceHintSession *(*)(
    APerformanceHintManager *, const int32_t *, size_t, int64_t);
using PfnPerfReportDuration = int (*)(APerformanceHintSession *, int64_t);
using PfnPerfUpdateTarget = int (*)(APerformanceHintSession *, int64_t);
using PfnPerfCloseSession = void (*)(APerformanceHintSession *);
using PfnPerfSetThreads = int (*)(APerformanceHintSession *, const pid_t *, size_t);

using PfnThermalAcquire = AThermalManager *(*)();
using PfnThermalRelease = void (*)(AThermalManager *);
using PfnThermalHeadroom = float (*)(AThermalManager *, int);
using PfnThermalStatus = int (*)(AThermalManager *);

using EglSwapBuffersFn = unsigned int (*)(void *display, void *surface);
using JniGetCreatedJavaVMsFn = jint (*)(JavaVM **, jsize, jsize *);

struct AdpfApi {
  void *libAndroid = nullptr;
  PfnPerfGetManager perfGetManager = nullptr;
  PfnPerfCreateSession perfCreateSession = nullptr;
  PfnPerfReportDuration perfReportDuration = nullptr;
  PfnPerfUpdateTarget perfUpdateTarget = nullptr;
  PfnPerfCloseSession perfCloseSession = nullptr;
  PfnPerfSetThreads perfSetThreads = nullptr;

  PfnThermalAcquire thermalAcquire = nullptr;
  PfnThermalRelease thermalRelease = nullptr;
  PfnThermalHeadroom thermalHeadroom = nullptr;
  PfnThermalStatus thermalStatus = nullptr;

  void load() {
    libAndroid = dlopen("libandroid.so", RTLD_NOW);
    if (!libAndroid) return;
    perfGetManager = reinterpret_cast<PfnPerfGetManager>(dlsym(libAndroid, "APerformanceHint_getManager"));
    perfCreateSession = reinterpret_cast<PfnPerfCreateSession>(dlsym(libAndroid, "APerformanceHint_createSession"));
    perfReportDuration = reinterpret_cast<PfnPerfReportDuration>(dlsym(libAndroid, "APerformanceHint_reportActualWorkDuration"));
    perfUpdateTarget = reinterpret_cast<PfnPerfUpdateTarget>(dlsym(libAndroid, "APerformanceHint_updateTargetWorkDuration"));
    perfCloseSession = reinterpret_cast<PfnPerfCloseSession>(dlsym(libAndroid, "APerformanceHint_closeSession"));
    perfSetThreads = reinterpret_cast<PfnPerfSetThreads>(dlsym(libAndroid, "APerformanceHint_setThreads"));

    thermalAcquire = reinterpret_cast<PfnThermalAcquire>(dlsym(libAndroid, "AThermal_acquireManager"));
    thermalRelease = reinterpret_cast<PfnThermalRelease>(dlsym(libAndroid, "AThermal_releaseManager"));
    thermalHeadroom = reinterpret_cast<PfnThermalHeadroom>(dlsym(libAndroid, "AThermal_getThermalHeadroom"));
    thermalStatus = reinterpret_cast<PfnThermalStatus>(dlsym(libAndroid, "AThermal_getCurrentThermalStatus"));
  }

  bool hasPerfHint() const {
    return perfGetManager && perfCreateSession && perfReportDuration && perfCloseSession;
  }

  bool hasThermal() const {
    return thermalAcquire && thermalRelease && (thermalHeadroom || thermalStatus);
  }
};

const char *thermalStatusName(int status) {
  switch (status) {
    case 0: return "NONE";
    case 1: return "LIGHT";
    case 2: return "MODERATE";
    case 3: return "SEVERE";
    case 4: return "CRITICAL";
    case 5: return "EMERGENCY";
    case 6: return "SHUTDOWN";
    default: return "UNKNOWN";
  }
}

int64_t monoNowNs() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + static_cast<int64_t>(ts.tv_nsec);
}

double monoNowSec() {
  return static_cast<double>(monoNowNs()) * 1e-9;
}

int32_t currentTid() {
  return static_cast<int32_t>(syscall(SYS_gettid));
}

bool containsCaseInsensitive(const std::string &haystack, const char *needle) {
  const size_t nlen = std::strlen(needle);
  if (nlen == 0 || haystack.size() < nlen) return false;
  for (size_t i = 0; i + nlen <= haystack.size(); ++i) {
    bool match = true;
    for (size_t j = 0; j < nlen; ++j) {
      char a = haystack[i + j];
      char b = needle[j];
      if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
      if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
      if (a != b) { match = false; break; }
    }
    if (match) return true;
  }
  return false;
}

// Discovers main + render thread TIDs by reading /proc/self/task/*/comm.
std::vector<int32_t> discoverMainAndRenderTids(int32_t observedRenderTid) {
  std::vector<int32_t> tids;
  auto addUnique = [&tids](int32_t tid) {
    if (tid <= 0) return;
    if (std::find(tids.begin(), tids.end(), tid) == tids.end()) {
      tids.push_back(tid);
    }
  };

  if (observedRenderTid > 0) {
    addUnique(observedRenderTid);
  }
  // Process leader PID is Android's main UI/activity thread.
  addUnique(static_cast<int32_t>(getpid()));

  DIR *dir = opendir("/proc/self/task");
  if (!dir) return tids;

  struct dirent *ent = nullptr;
  while ((ent = readdir(dir)) != nullptr) {
    if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
    const int32_t tid = std::atoi(ent->d_name);
    if (tid <= 0) continue;

    char path[96];
    std::snprintf(path, sizeof(path), "/proc/self/task/%s/comm", ent->d_name);
    FILE *f = std::fopen(path, "r");
    if (!f) continue;
    char commBuf[64]{};
    const size_t n = std::fread(commBuf, 1, sizeof(commBuf) - 1, f);
    std::fclose(f);
    if (n == 0) continue;
    std::string comm(commBuf, n);
    while (!comm.empty() && (comm.back() == '\n' || comm.back() == '\r')) comm.pop_back();

    // Match Bedrock's main game thread and render/GL/bgfx threads by name.
    if (containsCaseInsensitive(comm, "render") ||
        containsCaseInsensitive(comm, "bgfx") ||
        containsCaseInsensitive(comm, "glthread") ||
        containsCaseInsensitive(comm, "gamethread") ||
        containsCaseInsensitive(comm, "nativethread") ||
        containsCaseInsensitive(comm, "mainthread") ||
        containsCaseInsensitive(comm, "mcpe")) {
      addUnique(tid);
      if (tids.size() >= 8) break;
    }
  }
  closedir(dir);
  return tids;
}

// ---- Optional Android 13 (API 33+) GameManager.setGameState via JNI ----

bool gGameStateUnsupportedLogged = false;
std::atomic<int> gLastGameStateSent{-1};  // -1=none, 0=loading, 1=gameplay

bool trySetAndroidGameState(bool isLoading) {
  const int stateCode = isLoading ? 0 : 1;
  if (gLastGameStateSent.load(std::memory_order_relaxed) == stateCode) {
    return true;
  }

  auto *getVMs = reinterpret_cast<JniGetCreatedJavaVMsFn>(
      dlsym(RTLD_DEFAULT, "JNI_GetCreatedJavaVMs"));
  if (!getVMs) {
    if (void *art = dlopen("libart.so", RTLD_NOLOAD)) {
      getVMs = reinterpret_cast<JniGetCreatedJavaVMsFn>(dlsym(art, "JNI_GetCreatedJavaVMs"));
    }
  }
  if (!getVMs) {
    if (!gGameStateUnsupportedLogged) {
      gGameStateUnsupportedLogged = true;
      logInfo("GameManager: JNI_GetCreatedJavaVMs unavailable — skipping GameState hints");
    }
    return false;
  }

  JavaVM *vm = nullptr;
  jsize vmCount = 0;
  if (getVMs(&vm, 1, &vmCount) != JNI_OK || vmCount <= 0 || !vm) {
    return false;
  }

  JNIEnv *env = nullptr;
  bool didAttach = false;
  const jint envRes = vm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6);
  if (envRes == JNI_EDETACHED) {
    if (vm->AttachCurrentThread(&env, nullptr) != JNI_OK || !env) {
      return false;
    }
    didAttach = true;
  } else if (envRes != JNI_OK || !env) {
    return false;
  }

  auto clearExc = [env]() -> bool {
    if (env->ExceptionCheck()) {
      env->ExceptionClear();
      return true;
    }
    return false;
  };

  bool ok = false;
  do {
    // Check Build.VERSION.SDK_INT >= 33 before touching android.app.GameState.
    jclass versionCls = env->FindClass("android/os/Build$VERSION");
    if (clearExc() || !versionCls) break;
    jfieldID sdkField = env->GetStaticFieldID(versionCls, "SDK_INT", "I");
    if (clearExc() || !sdkField) {
      env->DeleteLocalRef(versionCls);
      break;
    }
    const jint sdkInt = env->GetStaticIntField(versionCls, sdkField);
    env->DeleteLocalRef(versionCls);
    if (clearExc() || sdkInt < 33) {
      if (!gGameStateUnsupportedLogged) {
        gGameStateUnsupportedLogged = true;
        logInfo("GameManager: Android API %d < 33 — skipping GameState hints", static_cast<int>(sdkInt));
      }
      break;
    }

    jclass actThreadCls = env->FindClass("android/app/ActivityThread");
    if (clearExc() || !actThreadCls) break;
    jmethodID curAppMid = env->GetStaticMethodID(
        actThreadCls, "currentApplication", "()Landroid/app/Application;");
    if (clearExc() || !curAppMid) {
      env->DeleteLocalRef(actThreadCls);
      break;
    }
    jobject appObj = env->CallStaticObjectMethod(actThreadCls, curAppMid);
    env->DeleteLocalRef(actThreadCls);
    if (clearExc() || !appObj) break;

    jclass ctxCls = env->FindClass("android/content/Context");
    if (clearExc() || !ctxCls) {
      env->DeleteLocalRef(appObj);
      break;
    }
    jmethodID getSvcMid = env->GetMethodID(
        ctxCls, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;");
    env->DeleteLocalRef(ctxCls);
    if (clearExc() || !getSvcMid) {
      env->DeleteLocalRef(appObj);
      break;
    }

    jstring svcName = env->NewStringUTF("game");
    jobject gmObj = env->CallObjectMethod(appObj, getSvcMid, svcName);
    env->DeleteLocalRef(svcName);
    env->DeleteLocalRef(appObj);
    if (clearExc() || !gmObj) break;

    jclass gmCls = env->FindClass("android/app/GameManager");
    jclass gsCls = env->FindClass("android/app/GameState");
    if (clearExc() || !gmCls || !gsCls) {
      if (gmCls) env->DeleteLocalRef(gmCls);
      if (gsCls) env->DeleteLocalRef(gsCls);
      env->DeleteLocalRef(gmObj);
      break;
    }

    // Look up GameState mode constant cleanly (fallback: MODE_NONE=1, MODE_GAMEPLAY_UNINTERRUPTIBLE=3).
    jint mode = isLoading ? 1 : 3;
    const char *modeFieldName = isLoading ? "MODE_NONE" : "MODE_GAMEPLAY_UNINTERRUPTIBLE";
    if (jfieldID modeFid = env->GetStaticFieldID(gsCls, modeFieldName, "I"); !clearExc() && modeFid) {
      mode = env->GetStaticIntField(gsCls, modeFid);
      clearExc();
    }

    jmethodID gsCtor = env->GetMethodID(gsCls, "<init>", "(ZI)V");
    jmethodID setStateMid = env->GetMethodID(gmCls, "setGameState", "(Landroid/app/GameState;)V");
    if (!clearExc() && gsCtor && setStateMid) {
      jobject gsObj = env->NewObject(gsCls, gsCtor, isLoading ? JNI_TRUE : JNI_FALSE, mode);
      if (!clearExc() && gsObj) {
        env->CallVoidMethod(gmObj, setStateMid, gsObj);
        if (!clearExc()) {
          ok = true;
        }
        env->DeleteLocalRef(gsObj);
      }
    }

    env->DeleteLocalRef(gsCls);
    env->DeleteLocalRef(gmCls);
    env->DeleteLocalRef(gmObj);
  } while (false);

  if (didAttach) {
    vm->DetachCurrentThread();
  }

  if (ok) {
    gLastGameStateSent.store(stateCode, std::memory_order_relaxed);
    logInfo("GameManager: setGameState(%s)", isLoading ? "loading" : "gameplay");
  } else if (!gGameStateUnsupportedLogged) {
    gGameStateUnsupportedLogged = true;
    logInfo("GameManager: setGameState unreachable — skipping");
  }
  return ok;
}

// ---- Runtime state ----

BoostConfig gCfg{};
AdpfApi gAdpf{};

std::mutex gPerfSessionMutex;
APerformanceHintManager *gPerfMgr = nullptr;
APerformanceHintSession *gPerfSession = nullptr;
std::vector<int32_t> gSessionTids;
int64_t gTargetWorkNs = 16666667LL;  // 16.67 ms (60 Hz)

std::atomic<int32_t> gObservedRenderTid{0};
std::atomic<float> gLatestHeadroom{NAN};
std::atomic<int> gLatestThermalStatus{-1};

std::mutex gEglSwapMutex;
void *gEglSwapTarget = nullptr, *gEglSwapChain = nullptr;
std::atomic<int> gCap{0}, gScale{100};

std::atomic_bool gRunning{false};
std::mutex gStopMutex;
std::condition_variable gStopCv;
std::thread gThermalThread;

// Frame pacing & 1 Hz telemetry state (accessed on the EGL render thread).
int64_t gLastSwapExitNs = 0;
int64_t gWindowStartNs = 0;
uint32_t gWindowFrames = 0;
double gWindowFrameMsSum = 0.0;
std::atomic_bool gGameplaySignaled{false};

void updateOrCreatePerfSessionLocked(int32_t renderTid) {
  if (!gCfg.adpf || !gAdpf.hasPerfHint()) return;
  if (!gPerfMgr) {
    gPerfMgr = gAdpf.perfGetManager();
    if (!gPerfMgr) return;
  }

  std::vector<int32_t> tids = discoverMainAndRenderTids(renderTid);
  if (tids.empty()) return;

  if (!gPerfSession) {
    gPerfSession = gAdpf.perfCreateSession(gPerfMgr, tids.data(), tids.size(), gTargetWorkNs);
    if (gPerfSession) {
      gSessionTids = std::move(tids);
      logInfo("ADPF: created APerformanceHintSession (%zu threads, target=%.2f ms)",
              gSessionTids.size(), static_cast<double>(gTargetWorkNs) * 1e-6);
    } else {
      logInfo("ADPF: APerformanceHint_createSession returned null (vendor PowerHAL may not support hints)");
    }
    return;
  }

  // If render thread wasn't in the initial set, update the session.
  if (renderTid > 0 &&
      std::find(gSessionTids.begin(), gSessionTids.end(), renderTid) == gSessionTids.end()) {
    if (gAdpf.perfSetThreads) {
      std::vector<pid_t> pids(tids.begin(), tids.end());
      if (gAdpf.perfSetThreads(gPerfSession, pids.data(), pids.size()) == 0) {
        gSessionTids = std::move(tids);
        logInfo("ADPF: updated hint session threads with render tid=%d (%zu total)",
                renderTid, gSessionTids.size());
        return;
      }
    }
    // Fallback on API 31-33 without setThreads: recreate session with the real render thread included.
    gAdpf.perfCloseSession(gPerfSession);
    gPerfSession = gAdpf.perfCreateSession(gPerfMgr, tids.data(), tids.size(), gTargetWorkNs);
    if (gPerfSession) {
      gSessionTids = std::move(tids);
      logInfo("ADPF: recreated hint session with render tid=%d (%zu total)",
              renderTid, gSessionTids.size());
    }
  }
}

void reportFrameWorkToAdpf(int64_t workDurationNs, int32_t renderTid) {
  if (!gCfg.adpf || !gAdpf.hasPerfHint()) return;
  // Clamp outliers (pause/loading spikes or sub-100us anomalies) before reporting.
  if (workDurationNs < 100000LL || workDurationNs > 250000000LL) return;

  if (gObservedRenderTid.exchange(renderTid, std::memory_order_relaxed) != renderTid) {
    std::lock_guard lock(gPerfSessionMutex);
    updateOrCreatePerfSessionLocked(renderTid);
  }

  std::lock_guard lock(gPerfSessionMutex);
  if (gPerfSession && gAdpf.perfReportDuration) {
    gAdpf.perfReportDuration(gPerfSession, workDurationNs);
  }
}

void emitStatusLine(double fps, double avgFrameMs) {
  const int scale = gCfg.turbo ? turboScale() : renderScaleActivePercent();
  const float headroom = gLatestHeadroom.load(std::memory_order_relaxed);
  const int tStatus = gLatestThermalStatus.load(std::memory_order_relaxed);
  char headroomBuf[32];
  if (std::isfinite(headroom) && headroom >= 0.0f) {
    std::snprintf(headroomBuf, sizeof(headroomBuf), "%.2f", headroom);
  } else {
    std::snprintf(headroomBuf, sizeof(headroomBuf), "n/a");
  }
  logInfo("status: fps=%.1f frame_ms=%.2f scale=%d%% headroom=%s thermal=%s(%d)",
          fps, avgFrameMs, scale, headroomBuf, thermalStatusName(tStatus), tStatus);
}

int64_t pace(int64_t previous, int64_t nowNs) {
  const int cap = gCap.load();
  if (cap > 0 && previous > 0) {
    const int64_t minFrameNs = 1000000000LL / static_cast<int64_t>(cap);
    const int64_t targetNs = previous + minFrameNs;
    const int64_t remainingNs = targetNs - nowNs;
    if (remainingNs > 500000LL && remainingNs < 200000000LL) {
      timespec absTs{};
      absTs.tv_sec = static_cast<time_t>(targetNs / 1000000000LL);
      absTs.tv_nsec = static_cast<long>(targetNs % 1000000000LL);
      clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &absTs, nullptr);
      nowNs = monoNowNs();
    }
  }

  return nowNs;
}

void drawGlFpsOverlay(void *display, void *surface) {
  if (!fps_overlay::isEnabled()) return;
  auto dpy = static_cast<EGLDisplay>(display);
  auto surf = static_cast<EGLSurface>(surface);
  if (dpy == EGL_NO_DISPLAY || surf == EGL_NO_SURFACE) return;
  if (eglGetCurrentContext() == EGL_NO_CONTEXT || eglGetCurrentSurface(EGL_DRAW) != surf) return;
  EGLint surfW = 0, surfH = 0;
  if (!eglQuerySurface(dpy, surf, EGL_WIDTH, &surfW) ||
      !eglQuerySurface(dpy, surf, EGL_HEIGHT, &surfH) ||
      surfW < 64 || surfH < 64) {
    return;
  }

  const int fps = fps_overlay::sampleCurrentFps();
  const fps_overlay::Rect box = fps_overlay::backingBox(fps, surfW, surfH);
  if (box.w <= 0 || box.h <= 0) return;
  const auto segs = fps_overlay::segments(fps, surfW, surfH);
  if (segs.empty()) return;

  GLint prevFbo = 0;
  glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prevFbo);
  const GLboolean prevScissorTest = glIsEnabled(GL_SCISSOR_TEST);
  GLint prevScissorBox[4] = {};
  glGetIntegerv(GL_SCISSOR_BOX, prevScissorBox);
  GLfloat prevClearColor[4] = {};
  glGetFloatv(GL_COLOR_CLEAR_VALUE, prevClearColor);
  GLboolean prevColorMask[4] = {GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE};
  glGetBooleanv(GL_COLOR_WRITEMASK, prevColorMask);

  if (prevFbo != 0) glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
  glEnable(GL_SCISSOR_TEST);
  glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

  auto clearRect = [surfH](const fps_overlay::Rect &r) {
    const GLint glY = surfH - (r.y + r.h);
    if (r.w > 0 && r.h > 0 && r.x >= 0 && glY >= 0) {
      glScissor(r.x, glY, r.w, r.h);
      glClear(GL_COLOR_BUFFER_BIT);
    }
  };

  glClearColor(0.05f, 0.05f, 0.07f, 1.0f);
  clearRect(box);
  glClearColor(1.0f, 1.0f, 1.0f, 1.0f);
  for (const auto &r : segs) clearRect(r);

  glClearColor(prevClearColor[0], prevClearColor[1], prevClearColor[2], prevClearColor[3]);
  glColorMask(prevColorMask[0], prevColorMask[1], prevColorMask[2], prevColorMask[3]);
  glScissor(prevScissorBox[0], prevScissorBox[1], prevScissorBox[2], prevScissorBox[3]);
  if (!prevScissorTest) glDisable(GL_SCISSOR_TEST);
  if (prevFbo != 0) glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(prevFbo));
}

unsigned int eglSwapBuffersDetour(void *display, void *surface) {
  EglSwapBuffersFn orig = nullptr;
  while (!(orig = reinterpret_cast<EglSwapBuffersFn>(__atomic_load_n(&gEglSwapChain, __ATOMIC_ACQUIRE)))) {
    std::this_thread::yield();
  }

  auto swap = [&] {
    const auto ret = orig(display, surface);
    if (ret && status::active.load(std::memory_order_relaxed) == RendererMode::Gl)
      status::frames.fetch_add(1, std::memory_order_relaxed);
    return ret;
  };
  const auto mode = status::active.load(std::memory_order_relaxed);
  if (mode == RendererMode::Vulkan || mode == RendererMode::VulkanClear) return orig(display, surface);

  const int64_t swapEnterNs = monoNowNs();
  const int32_t tid = currentTid();

  // Report CPU+driver frame work duration since end of previous swap+cap.
  if (gLastSwapExitNs > 0 && swapEnterNs > gLastSwapExitNs) {
    reportFrameWorkToAdpf(swapEnterNs - gLastSwapExitNs, tid);
  }

  drawGlFpsOverlay(display, surface);
  const unsigned int ret = swap();
  int64_t nowNs = monoNowNs();

  if (!gCfg.turbo) nowNs = pace(gLastSwapExitNs, nowNs);

  if (gLastSwapExitNs > 0 && nowNs > gLastSwapExitNs) {
    const double frameMs = static_cast<double>(nowNs - gLastSwapExitNs) * 1e-6;
    if (frameMs > 0.0 && frameMs < 5000.0) {
      gWindowFrameMsSum += frameMs;
      ++gWindowFrames;
    }
  }
  gLastSwapExitNs = nowNs;

  if (gWindowStartNs == 0) {
    gWindowStartNs = nowNs;
  } else if ((nowNs - gWindowStartNs) >= 1000000000LL) {
    const double elapsedSec = static_cast<double>(nowNs - gWindowStartNs) * 1e-9;
    const double fps = elapsedSec > 0.0 ? (static_cast<double>(gWindowFrames) / elapsedSec) : 0.0;
    const double avgMs = gWindowFrames > 0 ? (gWindowFrameMsSum / static_cast<double>(gWindowFrames)) : 0.0;
    emitStatusLine(fps, avgMs);
    gWindowStartNs = nowNs;
    gWindowFrames = 0;
    gWindowFrameMsSum = 0.0;

    // Transition GameManager state from loading -> gameplay once frames are actively presenting.
    if (gCfg.adpf && !gGameplaySignaled.exchange(true, std::memory_order_acq_rel)) {
      std::thread([] { trySetAndroidGameState(false); }).detach();
    }
  }

  return ret;
}

// Read the active launcher's options only when they share a game directory.
int readDistance(std::filesystem::path dir) {
  for (unsigned i = 0; i < 8 && !dir.empty() && dir.has_parent_path(); ++i, dir = dir.parent_path()) {
    for (const char *name : {"minecraftpe/options.txt", "games/com.mojang/minecraftpe/options.txt"}) {
      std::ifstream file(dir / name);
      if (!file) continue;
      std::string line;
      while (std::getline(file, line)) {
        int blocks;
        if (std::sscanf(line.c_str(), "gfx_viewdistance:%d", &blocks) == 1 &&
            blocks >= 32 && blocks <= 2048 && blocks % 16 == 0) return blocks / 16;
      }
      return -1;
    }
  }
  return -1;
}

// AThermal exposes severity and headroom. The battery broadcast supplies a
// separate temperature in tenths of a degree, never presented as GPU die heat.
void readAndroidSensors(int &hz, int &temp) {
  auto *vm = static_cast<JavaVM *>(gCfg.javaVm);
  JNIEnv *e = nullptr;
  if (!vm || vm->AttachCurrentThread(&e, nullptr) != JNI_OK || !e) return;
  auto valid = [&](auto value) { return !e->ExceptionCheck() && value != nullptr; };
  do {
    auto activity = e->FindClass("android/app/ActivityThread");
    if (!valid(activity)) break;
    auto getApp = e->GetStaticMethodID(activity, "currentApplication", "()Landroid/app/Application;");
    if (!valid(getApp)) break;
    auto app = e->CallStaticObjectMethod(activity, getApp);
    if (!valid(app)) break;
    auto context = e->FindClass("android/content/Context");
    if (!valid(context)) break;
    if (gCfg.fpsCap == -1) {
      auto service = e->GetMethodID(context, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;");
      if (!valid(service)) break;
      auto window = e->NewStringUTF("window");
      if (!valid(window)) break;
      auto wm = e->CallObjectMethod(app, service, window);
      if (!valid(wm)) break;
      auto cls = e->FindClass("android/view/WindowManager");
      if (!valid(cls)) break;
      auto get = e->GetMethodID(cls, "getDefaultDisplay", "()Landroid/view/Display;");
      if (!valid(get)) break;
      auto display = e->CallObjectMethod(wm, get);
      if (!valid(display)) break;
      auto type = e->FindClass("android/view/Display");
      if (!valid(type)) break;
      auto rate = e->GetMethodID(type, "getRefreshRate", "()F");
      if (!valid(rate)) break;
      float value = e->CallFloatMethod(display, rate);
      if (e->ExceptionCheck()) break;
      if (value >= 15 && value <= 360) hz = static_cast<int>(std::lround(value));
    }
    if (!metrics::enabled) break;
    auto filter = e->FindClass("android/content/IntentFilter");
    if (!valid(filter)) break;
    auto ctor = e->GetMethodID(filter, "<init>", "(Ljava/lang/String;)V");
    if (!valid(ctor)) break;
    auto action = e->NewStringUTF("android.intent.action.BATTERY_CHANGED");
    if (!valid(action)) break;
    auto battery = e->NewObject(filter, ctor, action);
    if (!valid(battery)) break;
    auto receive = e->GetMethodID(context, "registerReceiver",
        "(Landroid/content/BroadcastReceiver;Landroid/content/IntentFilter;)Landroid/content/Intent;");
    if (!valid(receive)) break;
    auto intent = e->CallObjectMethod(app, receive, nullptr, battery);
    if (!valid(intent)) break;
    auto type = e->FindClass("android/content/Intent");
    if (!valid(type)) break;
    auto extra = e->GetMethodID(type, "getIntExtra", "(Ljava/lang/String;I)I");
    if (!valid(extra)) break;
    auto key = e->NewStringUTF("temperature");
    if (!valid(key)) break;
    int value = e->CallIntMethod(intent, extra, key, -1);
    if (!e->ExceptionCheck() && value >= 0 && value < 1000) temp = value;
  } while (false);
  if (e->ExceptionCheck()) e->ExceptionClear();
  vm->DetachCurrentThread();
}

void thermalMonitorLoop() {
  AThermalManager *thermalMgr = nullptr;
  if ((gCfg.adpf || gCfg.adaptive || metrics::enabled) && gAdpf.hasThermal()) {
    thermalMgr = gAdpf.thermalAcquire();
    if (thermalMgr) {
      logInfo("AThermal: manager acquired (polling headroom every 2s, adaptive=%s, minScale=%d%%)",
              gCfg.adaptive ? "on" : "off", gCfg.minScale);
    } else {
      logInfo("AThermal: AThermal_acquireManager returned null — thermal polling disabled");
    }
  }

  QualityLadderParams ladderParams{};
  ladderParams.baseScale = gCfg.renderScale;
  ladderParams.minScale = gCfg.minScale;
  ladderParams.adaptive = gCfg.adaptive;
  QualityLadder ladder(ladderParams);
  QualityLadder capLadder({.baseScale = 65, .minScale = 50, .adaptive = gCfg.turbo && gCfg.adaptive});
  unsigned tick = 0;
  int temp = -1;
  int baseCap = gCfg.fpsCap;
  if (!thermalMgr && (metrics::enabled || gCfg.adaptive)) wyvern::logWarn("AThermal unavailable");

  // Initial GameManager loading hint (best-effort, non-blocking).
  // Vulkan presents outside the EGL hook that ends this state, so it would claim "loading" for the whole session.
  if (gCfg.adpf && !gCfg.vulkan) {
    trySetAndroidGameState(true);
  }

  while (gRunning.load(std::memory_order_acquire)) {
    if (tick++ % 5 == 0) {
      int hz = 0;
      temp = -1;
      if (metrics::enabled || gCfg.fpsCap == -1) readAndroidSensors(hz, temp);
      if (gCfg.fpsCap == -1) {
        if (hz != baseCap) {
          baseCap = hz;
          wyvern::logInfo("Display cap %d Hz (0 = unavailable, cap disabled)", hz);
        }
        gCap = heatCap(baseCap, (65 - capLadder.currentScale()) / 5);
      }
      if (metrics::enabled) metrics::chunks(readDistance(gCfg.directory));
    }
    if (thermalMgr) {
      int status = -1;
      if (gAdpf.thermalStatus) {
        status = gAdpf.thermalStatus(thermalMgr);
        gLatestThermalStatus.store(status, std::memory_order_relaxed);
      }

      float headroom = NAN;
      if (gAdpf.thermalHeadroom) {
        headroom = gAdpf.thermalHeadroom(thermalMgr, /*forecastSeconds=*/10);
        gLatestHeadroom.store(headroom, std::memory_order_relaxed);
      }

      const auto capStep = capLadder.update(headroom, monoNowSec());
      if (capStep.changed) {
        gCap = heatCap(baseCap, (65 - capStep.newScale) / 5);
        wyvern::logInfo("Thermal cap %d FPS", gCap.load());
      }
      if (std::isfinite(headroom) && headroom >= 0.0f) {
        const LadderDecision dec = ladder.update(headroom, monoNowSec());
        if (dec.changed) {
          logInfo("thermal ladder: %s %d%% -> %d%% (headroom=%.2f, thermal=%s(%d))",
                  dec.direction == LadderDirection::StepDown ? "STEP DOWN" : "STEP UP",
                  dec.oldScale, dec.newScale, dec.headroom, thermalStatusName(status), status);
          if (gCfg.turbo) {
            gScale = dec.newScale;
            wyvern::logInfo("Thermal world scale %d%%", dec.newScale);
          } else renderScaleSetTarget(dec.newScale);
        }
      }
    }

    if (metrics::enabled) metrics::thermal(gLatestThermalStatus, gLatestHeadroom, temp);

    // Periodically refresh ADPF session once the game's threads finish spawning.
    if (gCfg.adpf && gAdpf.hasPerfHint()) {
      std::lock_guard lock(gPerfSessionMutex);
      if (!gPerfSession) {
        updateOrCreatePerfSessionLocked(gObservedRenderTid.load(std::memory_order_relaxed));
      }
    }

    std::unique_lock lock(gStopMutex);
    gStopCv.wait_for(lock, std::chrono::seconds(2),
                     [] { return !gRunning.load(std::memory_order_acquire); });
  }

  if (thermalMgr && gAdpf.thermalRelease) {
    gAdpf.thermalRelease(thermalMgr);
  }
}

void installEglSwapHook() {
  std::lock_guard lock(gEglSwapMutex);
  if (gEglSwapTarget) return;
  void *eglLib = dlopen("libEGL.so", RTLD_NOLOAD | RTLD_NOW);
  if (!eglLib) {
    eglLib = dlopen("libEGL.so", RTLD_NOW);
  }
  void *sym = eglLib ? dlsym(eglLib, "eglSwapBuffers") : dlsym(RTLD_DEFAULT, "eglSwapBuffers");
  if (!sym) {
    wyvern::logError("EGL: eglSwapBuffers symbol not found — frame timing/cap disabled");
    return;
  }

  auto &orig = gEglSwapChain;
  if (pl::memory::hook(sym, reinterpret_cast<void *>(&eglSwapBuffersDetour), &orig) != 0 || !orig) {
    wyvern::logError("EGL: failed to hook eglSwapBuffers — frame timing/cap disabled");
    return;
  }
  gEglSwapTarget = sym;
  status::frameSource.store(true, std::memory_order_relaxed);
  logInfo("EGL: hooked eglSwapBuffers @ %p (fpsCap=%d)", sym, gCap.load());
}

#endif  // __ANDROID__

}  // namespace

// Apply the cap only to the game's flip, even if the launcher has EGL
// surfaces of its own or the optional global swap hook is unavailable.
void paceTurbo() {
#ifdef __ANDROID__
  thread_local int64_t last = 0;
  last = pace(last, monoNowNs());
#endif
}

int thermalStatus() {
#ifdef __ANDROID__
  return gLatestThermalStatus.load(std::memory_order_relaxed);
#else
  return -1;
#endif
}

int turboScale() {
#ifdef __ANDROID__
  return std::min(renderScaleTarget(), gScale.load(std::memory_order_relaxed));
#else
  return renderScaleTarget();
#endif
}

int turboSharpening() {
  return renderScaleSharpening();
}

void androidPerfStart(const BoostConfig &cfg) {
#ifndef __ANDROID__
  (void)cfg;
#else
  if (gRunning.exchange(true, std::memory_order_acq_rel)) return;
  gScale = cfg.renderScale;
  gCap = std::max(0, cfg.fpsCap);
  gGameplaySignaled = false;
  gLastSwapExitNs = gWindowStartNs = gWindowFrames = 0;
  gWindowFrameMsSum = 0;
  gLatestThermalStatus = -1;
  gLatestHeadroom = NAN;
  gCfg = cfg;
  gTargetWorkNs = (cfg.fpsCap > 0) ? (1000000000LL / static_cast<int64_t>(cfg.fpsCap)) : 16666667LL;

  gAdpf.load();
  if (cfg.adpf) {
    logInfo("ADPF: perfHint=%s thermal=%s",
            gAdpf.hasPerfHint() ? "available" : "missing",
            gAdpf.hasThermal() ? "available" : "missing");
    std::lock_guard lock(gPerfSessionMutex);
    updateOrCreatePerfSessionLocked(0);
  } else {
    logInfo("ADPF: disabled by config");
  }

  if (!cfg.vulkan) {
    fps_overlay::registerOnEnable([] { installEglSwapHook(); });
    if (!cfg.turbo || cfg.adpf || fps_overlay::isEnabled()) installEglSwapHook();
  }
  gThermalThread = std::thread(thermalMonitorLoop);
#endif
}

void androidPerfShutdown() {
#ifdef __ANDROID__
  fps_overlay::registerOnEnable(nullptr);
  if (!gRunning.exchange(false, std::memory_order_acq_rel)) return;
  gStopCv.notify_all();
  if (gThermalThread.joinable()) {
    gThermalThread.join();
    gCap = 0;
  }
  {
    std::lock_guard lock(gEglSwapMutex);
    if (gEglSwapTarget) {
      pl::memory::unhook(gEglSwapTarget, reinterpret_cast<void *>(&eglSwapBuffersDetour));
      gEglSwapTarget = nullptr;
    }
  }
  {
    std::lock_guard lock(gPerfSessionMutex);
    if (gPerfSession && gAdpf.perfCloseSession) {
      gAdpf.perfCloseSession(gPerfSession);
      gPerfSession = nullptr;
    }
    gSessionTids.clear();
  }
#endif
}

}  // namespace wyvern::boost

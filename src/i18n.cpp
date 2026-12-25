#include "i18n.hpp"

#include <cstdlib>
#include <utility>

#ifdef __ANDROID__
#include <dlfcn.h>
#include <jni.h>
#endif

namespace wyvern::i18n {
namespace {

struct Translation {
  std::string_view english;
  std::string_view chinese;
};

// English menu text -> Simplified Chinese. Keys must match the literals passed
// to tr() byte for byte; tests/i18n_coverage.py checks that.
constexpr Translation kChinese[] = {
    {"Renderer, Boost and diagnostics", "渲染器、Boost 与诊断"},
    {"Safe mode", "安全模式"},
    {"Restore previous settings", "恢复上一次的设置"},
    {"Restores the settings saved before safe mode. Restart Minecraft to apply.",
     "恢复进入安全模式前保存的设置。重启 Minecraft 后生效。"},
    {"Renderer: Vulkan", "渲染器：Vulkan"},
    {"Optimizations", "优化"},
    {"Settings", "设置"},
    {"Boost", "性能增强（Boost）"},
    {"Show FPS", "显示 FPS"},
    {"Strict Vulkan (no GL fallback)", "严格 Vulkan（不回退 GL）"},
    {"Measure frame times", "测量帧时间"},
    {"Uncap FPS", "解除 FPS 上限"},
    {"Fast terrain layer masks", "快速地形层遮罩"},
    {"Terrain material lookup cache", "地形材质查找缓存"},
    {"Fast visible chunk sorting", "快速可见区块排序"},
    {"Hide particles", "隐藏粒子"},
    {"Hide clouds", "隐藏云朵"},
    {"Hide rain and snow", "隐藏雨雪"},
    {"Hide actor shadows", "隐藏实体阴影"},
    {"Pause animated textures", "暂停动态纹理"},
    {"Draws an on-screen FPS readout in the top-left corner. Applies live.",
     "在左上角显示屏幕 FPS。即时生效。"},
    {"Log Vulkan failures and report renderer failure to Minecraft without switching to GL. Restart to apply.",
     "记录 Vulkan 故障并向 Minecraft 报告渲染器失败，不切换到 GL。重启后生效。"},
    {"Renders past the display refresh rate. Uses more battery and heat. Restart to apply.",
     "以高于屏幕刷新率的速度渲染。会更耗电、发热更大。重启后生效。"},
    {"Uses a self-calibrated lookup table for terrain layer masks. Identical appearance; applies live.",
     "使用自校准查找表计算地形层遮罩。画面不变；即时生效。"},
    {"Caches repeated terrain material map lookups. Identical appearance; applies live.",
     "缓存重复的地形材质查找。画面不变；即时生效。"},
    {"Pre-extracts chunk sort keys before sorting to cut CPU cache misses. Applies live.",
     "排序前预先提取区块排序键，减少 CPU 缓存未命中。即时生效。"},
    {"Skips particle render stages to save CPU and GPU work. Applies live.",
     "跳过粒子渲染阶段，节省 CPU 与 GPU 开销。即时生效。"},
    {"Skips cloud rendering. Applies live.", "跳过云朵渲染。即时生效。"},
    {"Skips rain and snow precipitation stages. Applies live.", "跳过雨雪降水阶段。即时生效。"},
    {"Skips entity drop-shadow rendering. Applies live.", "跳过实体投影渲染。即时生效。"},
    {"Pauses animated block texture uploads (water, lava, fire). Applies live.",
     "暂停方块动态纹理上传（水、岩浆、火）。即时生效。"},
    {"Entity cull distance", "实体剔除距离"},
    {" blocks", " 格"},
    {"Skips rendering distant entities and block entities beyond this distance (0 = off). Applies live.",
     "跳过超出该距离的远处实体与方块实体（0 = 关闭）。即时生效。"},
    {"Render scale", "渲染缩放"},
    {"Applies live when moved in a world (game always starts at 100%). Requires Boost.",
     "在世界中拖动即时生效（游戏始终以 100% 启动）。需要 Boost。"},
    {"Max Vulkan tier", "Vulkan 最高层级"},
    {"Active renderer: ", "当前渲染器："},
    {"Normal GL", "普通 GL"},
    {"GL Turbo", "GL Turbo"},
    {"Proxy", "代理"},
    {"Vulkan test pattern", "Vulkan 测试画面"},
    {"Vulkan", "Vulkan"},
    {"Live status", "实时状态"},
    {"GPU: ", "GPU："},
    {"Vulkan: ", "Vulkan："},
    {"FPS: ", "FPS："},
    {"Last error: ", "最近错误："},
    {"None", "无"},
    {"Unknown", "未知"},
    {"Unavailable", "不可用"},
    {" (active tier ", "（当前层级 "},
    {")", "）"},
    {" (API tier ", "（API 层级 "},
    {", inactive)", "，未启用）"},
    {"Save log to Downloads", "保存日志到下载目录"},
    {"Diagnostics", "诊断"},
    {"Saving log…", "正在保存日志…"},
    {"Previous settings restored. Restart Minecraft to apply.",
     "已恢复上一次的设置。重启 Minecraft 后生效。"},
    {"Could not restore previous settings.", "无法恢复上一次的设置。"},
};

#ifdef __ANDROID__
bool androidLocaleIsChinese() {
  using JniGetCreatedJavaVMsFn = jint (*)(JavaVM **, jsize, jsize *);

  auto *getVMs = reinterpret_cast<JniGetCreatedJavaVMsFn>(dlsym(RTLD_DEFAULT, "JNI_GetCreatedJavaVMs"));
  if (!getVMs) {
    if (void *art = dlopen("libart.so", RTLD_NOLOAD)) {
      getVMs = reinterpret_cast<JniGetCreatedJavaVMsFn>(dlsym(art, "JNI_GetCreatedJavaVMs"));
      dlclose(art);
    }
  }
  if (!getVMs) return false;

  JavaVM *vm = nullptr;
  jsize vmCount = 0;
  if (getVMs(&vm, 1, &vmCount) != JNI_OK || vmCount <= 0 || !vm) return false;

  JNIEnv *env = nullptr;
  bool attached = false;
  const jint envResult = vm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6);
  if (envResult == JNI_EDETACHED) {
    if (vm->AttachCurrentThread(&env, nullptr) != JNI_OK || !env) return false;
    attached = true;
  } else if (envResult != JNI_OK || !env) {
    return false;
  }

  bool isChinese = false;
  jclass localeClass = env->FindClass("java/util/Locale");
  if (!env->ExceptionCheck() && localeClass) {
    const jmethodID getDefault = env->GetStaticMethodID(localeClass, "getDefault", "()Ljava/util/Locale;");
    const jmethodID getLanguage = env->GetMethodID(localeClass, "getLanguage", "()Ljava/lang/String;");
    if (!env->ExceptionCheck() && getDefault && getLanguage) {
      jobject locale = env->CallStaticObjectMethod(localeClass, getDefault);
      if (!env->ExceptionCheck() && locale) {
        auto language = static_cast<jstring>(env->CallObjectMethod(locale, getLanguage));
        if (!env->ExceptionCheck() && language) {
          if (const char *text = env->GetStringUTFChars(language, nullptr)) {
            isChinese = std::string_view(text).starts_with("zh");
            env->ReleaseStringUTFChars(language, text);
          }
          env->DeleteLocalRef(language);
        }
        env->DeleteLocalRef(locale);
      }
    }
  }
  if (env->ExceptionCheck()) env->ExceptionClear();
  if (localeClass) env->DeleteLocalRef(localeClass);
  if (attached) vm->DetachCurrentThread();
  return isChinese;
}
#endif

bool detectChinese() {
  if (const char *value = std::getenv("WYVERN_UI_LANG"); value && *value) {
    const std::string_view lang(value);
    if (lang == "zh" || lang.starts_with("zh-") || lang.starts_with("zh_")) return true;
    if (lang == "en" || lang.starts_with("en-") || lang.starts_with("en_")) return false;
  }
#ifdef __ANDROID__
  return androidLocaleIsChinese();
#else
  return false;
#endif
}

}  // namespace

bool chinese() {
  static const bool value = detectChinese();
  return value;
}

std::string tr(std::string_view english) {
  if (!chinese()) return std::string(english);
  for (const auto &entry : kChinese) {
    if (entry.english == english) return std::string(entry.chinese);
  }
  return std::string(english);
}

}  // namespace wyvern::i18n

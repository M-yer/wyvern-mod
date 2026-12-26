#include "diagnostics.hpp"
#include "metrics.hpp"
#include "log.hpp"
#include "vk/device_policy.h"
#include "vk/gpu_quirks.h"
#include "vk/texture_dump.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <sstream>

#ifdef __ANDROID__
#include <dlfcn.h>
#include <sys/system_properties.h>
#include <vulkan/vulkan.h>
#endif

namespace wyvern {

void FpsStats::sample(uint64_t frames, double elapsed) {
  current = frames / elapsed;
  if (!frames) return;  // Don't count time spent suspended as a zero-FPS run.
  low = seconds ? std::min(low, current) : current;
  high = std::max(high, current);
  total += frames;
  seconds += elapsed;
}

std::string FpsStats::summary(bool chinese) const {
  if (!seconds) return chinese ? "等待帧" : "Waiting for frames";
  char buf[128];
  if (chinese) {
    std::snprintf(buf, sizeof(buf), "%.1f 当前，%.1f 平均，%.1f 最低，%.1f 最高",
                  current, total / seconds, low, high);
  } else {
    std::snprintf(buf, sizeof(buf), "%.1f current, %.1f avg, %.1f min, %.1f max",
                  current, total / seconds, low, high);
  }
  return buf;
}

#ifdef __ANDROID__
static std::string property(const char *key) {
  char value[PROP_VALUE_MAX]{};
  return __system_property_get(key, value) > 0 ? value : "Unknown";
}

// GL doesn't create a Wyvern Vulkan device. Query hardware properties once
// on the menu worker, with a private instance and no surface or logical device.
static void probeVulkan(Device &device, PFN_vkGetInstanceProcAddr proc) {
  if (!proc) {
    logWarn("diagnostics: libvulkan has no vkGetInstanceProcAddr, Vulkan info unavailable");
    return;
  }
  auto create = reinterpret_cast<PFN_vkCreateInstance>(proc(nullptr, "vkCreateInstance"));
  VkInstanceCreateInfo info{};
  info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
  VkInstance instance{};
  if (!create) {
    logWarn("diagnostics: libvulkan has no vkCreateInstance, Vulkan info unavailable");
    return;
  }
  if (const VkResult vr = create(&info, nullptr, &instance); vr != VK_SUCCESS) {
    logWarn("diagnostics: vkCreateInstance failed (VkResult %d), Vulkan info unavailable", static_cast<int>(vr));
    return;
  }
  auto destroy = reinterpret_cast<PFN_vkDestroyInstance>(proc(instance, "vkDestroyInstance"));
  auto enumerate = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(proc(instance, "vkEnumeratePhysicalDevices"));
  auto properties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(proc(instance, "vkGetPhysicalDeviceProperties"));
  VkPhysicalDevice gpu{};
  uint32_t count = 1;
  if (!enumerate || !properties) {
    logWarn("diagnostics: instance lacks vkEnumeratePhysicalDevices/vkGetPhysicalDeviceProperties");
  } else if (const VkResult vr = enumerate(instance, &count, &gpu); vr < VK_SUCCESS || !count) {
    logWarn("diagnostics: vkEnumeratePhysicalDevices gave VkResult %d, %u device(s)", static_cast<int>(vr), count);
  } else {
    VkPhysicalDeviceProperties props{};
    properties(gpu, &props);
    device.gpu = props.deviceName;
    device.vulkan = vk::formatVkVersion(props.apiVersion);
    vk::DeviceProbeInput probe;
    probe.deviceName = props.deviceName;
    probe.vendorId = props.vendorID;
    probe.deviceId = props.deviceID;
    probe.apiVersion = props.apiVersion;
    probe.driverVersion = props.driverVersion;
    const auto tier = vk::resolveCapabilityTier(probe);
    device.tier = static_cast<unsigned>(tier.tier);
    logInfo("diagnostics: vulkan %s tier=%s", vk::describeDevice(probe).c_str(), vk::wyvernTierName(tier.tier));
    logInfo("diagnostics: gpu quirks: %s",
            vk::formatGpuQuirks(vk::gpuQuirksFor(props.vendorID, props.driverVersion)).c_str());
    if (tier.tier == vk::WyvernTier::None)
      logWarn("diagnostics: no Wyvern tier for %s: Vulkan API %s is below required %s",
              props.deviceName, vk::formatVkVersion(props.apiVersion).c_str(),
              vk::formatVkVersion(vk::kMinRequiredVkVersion).c_str());
  }
  if (destroy) destroy(instance, nullptr);
}
#endif

Device probeDevice() {
  Device device;
#ifdef __ANDROID__
  device.model = property("ro.product.model");
  device.android = property("ro.build.version.release");
  device.gpu = property("ro.hardware.egl");
  if (void *lib = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL)) {
    probeVulkan(device, reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vkGetInstanceProcAddr")));
    dlclose(lib);
  }
#endif
  return device;
}

std::string saveLog(const std::filesystem::path &dataDir, const std::filesystem::path &downloads,
                    const Device &device, const status::Snapshot &live, const FpsStats &fps, bool chinese) {
  if (dataDir.empty()) return chinese ? "没有模组数据目录，日志未保存。" : "No mod data directory. Log not saved.";
  // Textures and per-draw bindings come from the render thread; only meaningful in Vulkan mode.
  if (live.mode == RendererMode::Vulkan && !downloads.empty()) texdump::request(downloads.string());
  logFlush();
  std::ifstream log(dataDir / "wyvern.log", std::ios::binary | std::ios::ate);
  const auto size = log.tellg();
  if (size < 0) return chinese ? "无法读取 wyvern.log，日志未保存。" : "Cannot read wyvern.log. Log not saved.";

  std::ostringstream header;
  header << "Wyvern\nModel: " << device.model << "\nAndroid: " << device.android
         << "\nGPU: " << live.gpu << "\nVulkan: " << live.vulkan
         << "\nMode: " << rendererModeName(live.mode) << "\nFPS: " << fps.summary()
         << "\n" << metrics::summary()
         << "\nLast error: " << (live.error.empty() ? "None" : live.error)
         << "\n\n--- wyvern.log ---\n";
  const auto summary = header.str();
  std::time_t now = std::time(nullptr);
  std::tm local{};
  localtime_r(&now, &local);
  char prefix[48];
  std::strftime(prefix, sizeof(prefix), "Wyvern-log-%Y%m%d-%H%M%S", &local);

  // Copy only the flushed prefix, without holding the logging lock across I/O.
  for (const auto &dir : {downloads, dataDir}) {
    if (dir.empty()) continue;
    for (int i = 0; i < 100; ++i) {
      const auto name = std::string(prefix) + (i ? "-" + std::to_string(i) : "") + ".txt";
      const auto path = dir / name;
      FILE *out = std::fopen(path.c_str(), "wx");
      if (!out) {
        if (errno == EEXIST) continue;
        break;
      }
      log.clear();
      log.seekg(0);
      bool ok = std::fwrite(summary.data(), 1, summary.size(), out) == summary.size();
      char buf[16384];
      for (std::streamoff left = size; ok && left > 0;) {
        const auto n = std::min<std::streamoff>(left, sizeof(buf));
        ok = log.read(buf, n) && std::fwrite(buf, 1, n, out) == static_cast<size_t>(n);
        left -= n;
      }
      if (std::fclose(out) == 0 && ok) {
        if (chinese) {
          return dir == downloads ? "已保存到下载目录：" + name
                                  : "下载目录不可用，已保存到 Wyvern 数据目录：" + name;
        }
        return dir == downloads ? "Saved to Downloads: " + name
                                : "Downloads unavailable. Saved in Wyvern data: " + name;
      }
      std::remove(path.c_str());
      break;
    }
  }
  return chinese ? "无法在下载目录或 Wyvern 数据目录保存日志。"
                 : "Could not save log in Downloads or Wyvern data.";
}

}  // namespace wyvern

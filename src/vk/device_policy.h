#pragma once

#include <cstdint>
#include <cstdio>
#include <sstream>
#include <string>
#include <vector>

namespace wyvern::vk {

constexpr uint32_t makeVkVersion(uint32_t major, uint32_t minor, uint32_t patch) {
  return (major << 22) | (minor << 12) | patch;
}

constexpr uint32_t vkVersionMajor(uint32_t v) { return (v >> 22) & 0x7fu; }
constexpr uint32_t vkVersionMinor(uint32_t v) { return (v >> 12) & 0x3ffu; }
constexpr uint32_t vkVersionPatch(uint32_t v) { return v & 0xfffu; }

constexpr uint32_t kMinRequiredVkVersion = makeVkVersion(1, 1, 0);
// A 1.0 device (e.g. PowerVR GE8320 on Android 9) is accepted only when it exposes VK_KHR_maintenance1,
// which the backend needs for the negative-height viewport Y flip. See docs in progress.md for the
// backend/shader_compiler work (enable the extension, target SPIR-V 1.0) that must land first.
constexpr uint32_t kMinVk10WithMaintenance1 = makeVkVersion(1, 0, 0);

inline std::string formatVkVersion(uint32_t v) {
  std::ostringstream oss;
  oss << vkVersionMajor(v) << "." << vkVersionMinor(v) << "." << vkVersionPatch(v);
  return oss.str();
}

// Driver version as the vendor encodes it. Arm, Qualcomm and most Android drivers use the standard
// major.minor.patch packing; the raw word is always printed too so odd encodings stay readable.
inline std::string formatDriverVersion(uint32_t v) {
  char raw[16];
  std::snprintf(raw, sizeof(raw), "0x%08x", v);
  return std::string(raw) + " (" + formatVkVersion(v) + ")";
}

struct DeviceProbeInput {
  std::string deviceName;
  uint32_t vendorId = 0;
  uint32_t deviceId = 0;
  uint32_t apiVersion = 0;
  uint32_t driverVersion = 0;
  uint32_t deviceType = 0;  // VkPhysicalDeviceType: 1=integrated, 2=discrete, 3=virtual, 4=cpu
  bool requireSurface = false;
  bool hasMaintenance1 = false;  // VK_KHR_maintenance1 (core in 1.1); set by the backend for 1.0 devices
  bool hasGraphicsQueue = false;
  bool hasPresentQueue = false;
  bool hasSwapchainExt = false;
  // Optional Vulkan 1.2/1.3/extension capabilities — NEVER required by the Vulkan 1.1 baseline.
  bool hasPushDescriptor = false;
  bool hasDynamicRendering = false;
  bool hasSynchronization2 = false;
  bool hasDepthClipControl = false;
  bool hasTimelineSemaphore = false;
  bool hasDescriptorIndexing = false;
  bool hasImagelessFramebuffer = false;
  bool hasExtendedDynamicState = false;
};

// Capability tiers from docs/SPEC.md:
// - Tier 1 (Vulkan 1.1 floor, e.g. Mali-G57 MC2): classic render passes + framebuffers,
//   classic barriers, descriptor sets, on-disk pipeline cache, no MSAA.
// - Tier 2 (Vulkan 1.2 or extensions): timeline semaphores, descriptor indexing, imageless framebuffers.
// - Tier 3 (Vulkan 1.3 or extensions): dynamic rendering, synchronization2, push descriptors,
//   extended dynamic state.
enum class WyvernTier : uint8_t {
  None = 0,
  Tier1_Vk11 = 1,
  Tier2_Vk12 = 2,
  Tier3_Vk13 = 3,
};

inline const char *wyvernTierName(WyvernTier tier) {
  switch (tier) {
    case WyvernTier::Tier1_Vk11: return "Tier1 (1.1 baseline)";
    case WyvernTier::Tier2_Vk12: return "Tier2 (1.1 + ext)";
    case WyvernTier::Tier3_Vk13: return "Tier3 (dynamic rendering + sync2)";
    case WyvernTier::None:
    default:
      return "None";
  }
}

struct WyvernTierFlags {
  WyvernTier tier = WyvernTier::None;
  // Tier 1 (Vulkan 1.1 floor — always enabled on any eligible device).
  bool classicRenderPass = false;
  bool pipelineCache = false;
  bool disableMsaa = true;
  // Tier 2 (Vulkan 1.2 / extensions).
  bool timelineSemaphore = false;
  bool descriptorIndexing = false;
  bool imagelessFramebuffer = false;
  // Tier 3 (Vulkan 1.3 / extensions).
  bool dynamicRendering = false;
  bool synchronization2 = false;
  bool pushDescriptor = false;
  bool extendedDynamicState = false;
};

// True when the device API level is usable: >= required, or a 1.0 device with VK_KHR_maintenance1.
inline bool meetsApiBaseline(const DeviceProbeInput &in, uint32_t required = kMinRequiredVkVersion) {
  return in.apiVersion >= required ||
         (required == kMinRequiredVkVersion && in.apiVersion >= kMinVk10WithMaintenance1 && in.hasMaintenance1);
}

inline WyvernTierFlags resolveCapabilityTier(const DeviceProbeInput &in,
                                             WyvernTier maxTier = WyvernTier::Tier3_Vk13) {
  WyvernTierFlags out{};
  if (!meetsApiBaseline(in) || maxTier == WyvernTier::None) {
    return out;
  }

  // Tier 1 baseline is always active for Vulkan >= 1.1.0.
  out.tier = WyvernTier::Tier1_Vk11;
  out.classicRenderPass = true;
  out.pipelineCache = true;
  out.disableMsaa = true;  // Tier 1 never uses MSAA (gpu_quirks.h: Mali additionally forbids it)

  if (maxTier >= WyvernTier::Tier2_Vk12) {
    const bool hasAnyTier2 = in.apiVersion >= makeVkVersion(1, 2, 0) ||
                             in.hasTimelineSemaphore ||
                             in.hasDescriptorIndexing ||
                             in.hasImagelessFramebuffer;
    if (hasAnyTier2) {
      out.tier = WyvernTier::Tier2_Vk12;
      out.timelineSemaphore = in.hasTimelineSemaphore || in.apiVersion >= makeVkVersion(1, 2, 0);
      out.descriptorIndexing = in.hasDescriptorIndexing || in.apiVersion >= makeVkVersion(1, 2, 0);
      out.imagelessFramebuffer = in.hasImagelessFramebuffer || in.apiVersion >= makeVkVersion(1, 2, 0);
    }
  }

  if (maxTier >= WyvernTier::Tier3_Vk13) {
    const bool hasTier3Core = in.apiVersion >= makeVkVersion(1, 3, 0) ||
                              (in.hasDynamicRendering && in.hasSynchronization2);
    if (hasTier3Core) {
      out.tier = WyvernTier::Tier3_Vk13;
      out.dynamicRendering = in.hasDynamicRendering || in.apiVersion >= makeVkVersion(1, 3, 0);
      out.synchronization2 = in.hasSynchronization2 || in.apiVersion >= makeVkVersion(1, 3, 0);
      out.pushDescriptor = in.hasPushDescriptor;
      out.extendedDynamicState = in.hasExtendedDynamicState || in.apiVersion >= makeVkVersion(1, 3, 0);
    }
  }

  return out;
}

inline std::string formatCapabilityTier(const WyvernTierFlags &f) {
  std::ostringstream oss;
  oss << wyvernTierName(f.tier)
      << " [T1: rp=" << (f.classicRenderPass ? 1 : 0)
      << " pcache=" << (f.pipelineCache ? 1 : 0)
      << " noMsaa=" << (f.disableMsaa ? 1 : 0)
      << " | T2: timeline=" << (f.timelineSemaphore ? 1 : 0)
      << " descIdx=" << (f.descriptorIndexing ? 1 : 0)
      << " imagelessFb=" << (f.imagelessFramebuffer ? 1 : 0)
      << " | T3: dynRender=" << (f.dynamicRendering ? 1 : 0)
      << " sync2=" << (f.synchronization2 ? 1 : 0)
      << " pushDesc=" << (f.pushDescriptor ? 1 : 0)
      << " extDynState=" << (f.extendedDynamicState ? 1 : 0)
      << "]";
  return oss.str();
}

// "Mali-G52 [vendor=0x13b5 device=0x72120000 driver=0x... (a.b.c) api=1.1.177]" for every log and reject line.
inline std::string describeDevice(const DeviceProbeInput &in) {
  char ids[48];
  std::snprintf(ids, sizeof(ids), "vendor=0x%04x device=0x%x", in.vendorId, in.deviceId);
  return in.deviceName + " [" + ids + " driver=" + formatDriverVersion(in.driverVersion) +
         " api=" + formatVkVersion(in.apiVersion) + "]";
}

struct DeviceEvalResult {
  bool eligible = false;
  int score = 0;
  std::string reason;  // human-readable explanation on rejection (or summary on accept)
};

// Pure Vulkan 1.1 baseline eligibility check:
// - Requires Vulkan >= 1.1.0, graphics queue, and (when windowed) present queue + VK_KHR_swapchain.
// - Never requires dynamic_rendering, synchronization2, push_descriptor, or depth_clip_control.
inline DeviceEvalResult evaluateVulkan11Device(const DeviceProbeInput &in,
                                               uint32_t minApiVersion = kMinRequiredVkVersion) {
  DeviceEvalResult res{};
  const uint32_t requiredApi = (minApiVersion >= kMinRequiredVkVersion) ? minApiVersion : kMinRequiredVkVersion;

  if (!meetsApiBaseline(in, requiredApi)) {
    res.eligible = false;
    res.reason = describeDevice(in) + ": Vulkan API " + formatVkVersion(in.apiVersion) +
                 " is below required baseline " + formatVkVersion(requiredApi);
    if (in.apiVersion < requiredApi && requiredApi == kMinRequiredVkVersion)
      res.reason += " (1.0 devices need VK_KHR_maintenance1, not exposed)";
    return res;
  }
  if (!in.hasGraphicsQueue) {
    res.eligible = false;
    res.reason = describeDevice(in) + ": no Vulkan queue family with VK_QUEUE_GRAPHICS_BIT";
    return res;
  }
  if (in.requireSurface) {
    if (!in.hasSwapchainExt) {
      res.eligible = false;
      res.reason = describeDevice(in) + ": missing required device extension VK_KHR_swapchain";
      return res;
    }
    if (!in.hasPresentQueue) {
      res.eligible = false;
      res.reason = describeDevice(in) + ": no queue family supports presentation to the Android surface";
      return res;
    }
  }

  res.eligible = true;
  // Prefer discrete > integrated > virtual > other > CPU.
  int typeScore = 100;
  if (in.deviceType == 2) typeScore = 1000;      // DISCRETE_GPU
  else if (in.deviceType == 1) typeScore = 800;  // INTEGRATED_GPU (typical mobile Mali/Adreno)
  else if (in.deviceType == 3) typeScore = 400;  // VIRTUAL_GPU
  else if (in.deviceType == 4) typeScore = 50;   // CPU

  res.score = typeScore + static_cast<int>(vkVersionMinor(in.apiVersion)) * 20 +
              (in.hasPushDescriptor ? 5 : 0) + (in.hasSynchronization2 ? 5 : 0);
  res.reason = describeDevice(in) + ": eligible";
  return res;
}

}  // namespace wyvern::vk

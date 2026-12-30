#include "wyvern_vk.h"

#include "device_policy.h"
#include "../adapter/view_rect.hpp"
#include "shader_blob.h"
#include "shader_cache.h"
#include "shader_compiler.h"
#include "shader_interface.h"

#define VK_NO_PROTOTYPES
#if defined(__ANDROID__)
#define VK_USE_PLATFORM_ANDROID_KHR
#include "../loader/status.hpp"
#include <cstdlib>
#include <atomic>
#include <mutex>
#include <thread>
#include <android/log.h>
#include <android/native_window.h>
#else
#include "tests/host_window.h"
#endif
#include <vulkan/vulkan.h>
#include "texture_dump.h"
#include "texture_format.h"
#include "descriptors.h"
#include "uniform_layout.h"
#include "buffer_copy_barriers.h"
#include "gpu_quirks.h"
#include "memory_pool.h"

#include <dlfcn.h>
#include <exception>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <mutex>
#include <sstream>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace wyvern::vk {
namespace {

constexpr uint32_t kMaxFramesInFlight = 2;
constexpr uint32_t kMaxSwapchainImages = 8;
constexpr uint32_t kMaxVsSamplers = 8;
constexpr uint32_t kMaxFsSamplers = 16;
constexpr VkDeviceSize kFrameUboCapacity = 2u * 1024u * 1024u;  // 2 MiB per frame in flight
constexpr VkDeviceSize kStagingRingCapacity = 8u * 1024u * 1024u;  // 8 MiB persistent texture staging ring
constexpr size_t kMaxOverflowBuffers = 512;  // small ones share memory blocks
constexpr VkDeviceSize kMaxOverflowBytes = 64u * 1024u * 1024u;
constexpr uint32_t kMaxDescriptorSetsPerFrame = 2048;
constexpr uint32_t kDescCacheCapacity = 2048;  // power of 2, open-addressed persistent per-frame-slot descriptor cache
constexpr uint32_t kDescCacheMaxBindings = 12;
constexpr uint32_t kMaxDynamicUbosPerProgram = 4;

constexpr uint32_t kTexChunkMagic = 0x00584554u;  // 'TEX\0'

thread_local std::string gLastError;

void setLastError(const std::string &msg) {
  gLastError = msg;
#if defined(__ANDROID__)
  status::setError(msg.c_str());
  __android_log_print(ANDROID_LOG_ERROR, "WyvernVK", "%s", msg.c_str());
#else
  std::fprintf(stderr, "[WyvernVK ERROR] %s\n", msg.c_str());
#endif
}

void logInfo(const std::string &msg) {
#if defined(__ANDROID__)
  __android_log_print(ANDROID_LOG_INFO, "WyvernVK", "%s", msg.c_str());
#else
  std::fprintf(stderr, "[WyvernVK] %s\n", msg.c_str());
#endif
}

// Upstream bgfx-style VkResult string helper (adapted from pinned vendor/bgfx/src/renderer_vk.cpp).
const char *vkResultName(VkResult r) {
  switch (r) {
    case VK_SUCCESS: return "VK_SUCCESS";
    case VK_NOT_READY: return "VK_NOT_READY";
    case VK_TIMEOUT: return "VK_TIMEOUT";
    case VK_SUBOPTIMAL_KHR: return "VK_SUBOPTIMAL_KHR";
    case VK_ERROR_OUT_OF_HOST_MEMORY: return "VK_ERROR_OUT_OF_HOST_MEMORY";
    case VK_ERROR_OUT_OF_DEVICE_MEMORY: return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
    case VK_ERROR_INITIALIZATION_FAILED: return "VK_ERROR_INITIALIZATION_FAILED";
    case VK_ERROR_DEVICE_LOST: return "VK_ERROR_DEVICE_LOST";
    case VK_ERROR_MEMORY_MAP_FAILED: return "VK_ERROR_MEMORY_MAP_FAILED";
    case VK_ERROR_LAYER_NOT_PRESENT: return "VK_ERROR_LAYER_NOT_PRESENT";
    case VK_ERROR_EXTENSION_NOT_PRESENT: return "VK_ERROR_EXTENSION_NOT_PRESENT";
    case VK_ERROR_FEATURE_NOT_PRESENT: return "VK_ERROR_FEATURE_NOT_PRESENT";
    case VK_ERROR_INCOMPATIBLE_DRIVER: return "VK_ERROR_INCOMPATIBLE_DRIVER";
    case VK_ERROR_SURFACE_LOST_KHR: return "VK_ERROR_SURFACE_LOST_KHR";
    case VK_ERROR_NATIVE_WINDOW_IN_USE_KHR: return "VK_ERROR_NATIVE_WINDOW_IN_USE_KHR";
    case VK_ERROR_OUT_OF_DATE_KHR: return "VK_ERROR_OUT_OF_DATE_KHR";
    default: return "VK_RESULT_UNKNOWN";
  }
}

struct VkDispatch {
  void *lib = nullptr;
  PFN_vkGetInstanceProcAddr getInstanceProcAddr = nullptr;

  // Global
  PFN_vkEnumerateInstanceVersion enumerateInstanceVersion = nullptr;
  PFN_vkEnumerateInstanceExtensionProperties enumerateInstanceExtensionProperties = nullptr;
  PFN_vkEnumerateInstanceLayerProperties enumerateInstanceLayerProperties = nullptr;
  PFN_vkCreateInstance createInstance = nullptr;

  // Instance
  PFN_vkDestroyInstance destroyInstance = nullptr;
  PFN_vkEnumeratePhysicalDevices enumeratePhysicalDevices = nullptr;
  PFN_vkGetPhysicalDeviceProperties getPhysicalDeviceProperties = nullptr;
  PFN_vkGetPhysicalDeviceFeatures getPhysicalDeviceFeatures = nullptr;
  PFN_vkGetPhysicalDeviceMemoryProperties getPhysicalDeviceMemoryProperties = nullptr;
  PFN_vkGetPhysicalDeviceImageFormatProperties imageProperties = nullptr;
  PFN_vkGetPhysicalDeviceFormatProperties getPhysicalDeviceFormatProperties = nullptr;
  PFN_vkGetPhysicalDeviceQueueFamilyProperties getPhysicalDeviceQueueFamilyProperties = nullptr;
  PFN_vkEnumerateDeviceExtensionProperties enumerateDeviceExtensionProperties = nullptr;
  PFN_vkCreateDevice createDevice = nullptr;
  PFN_vkGetDeviceProcAddr getDeviceProcAddr = nullptr;
  PFN_vkDestroySurfaceKHR destroySurfaceKHR = nullptr;
  PFN_vkGetPhysicalDeviceSurfaceSupportKHR getPhysicalDeviceSurfaceSupportKHR = nullptr;
  PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR getPhysicalDeviceSurfaceCapabilitiesKHR = nullptr;
  PFN_vkGetPhysicalDeviceSurfaceFormatsKHR getPhysicalDeviceSurfaceFormatsKHR = nullptr;
  PFN_vkGetPhysicalDeviceSurfacePresentModesKHR getPhysicalDeviceSurfacePresentModesKHR = nullptr;
#if defined(__ANDROID__)
  PFN_vkCreateAndroidSurfaceKHR createAndroidSurfaceKHR = nullptr;
#else
  PFN_vkCreateHeadlessSurfaceEXT createHeadlessSurfaceEXT = nullptr;
#endif

  // Device
  PFN_vkDestroyDevice destroyDevice = nullptr;
  PFN_vkGetDeviceQueue getDeviceQueue = nullptr;
  PFN_vkDeviceWaitIdle deviceWaitIdle = nullptr;
  PFN_vkCreateQueryPool createQueryPool = nullptr;
  PFN_vkDestroyQueryPool destroyQueryPool = nullptr;
  PFN_vkGetQueryPoolResults getQueryPoolResults = nullptr;
  PFN_vkCmdResetQueryPool cmdResetQueryPool = nullptr;
  PFN_vkCmdWriteTimestamp cmdWriteTimestamp = nullptr;
  PFN_vkGetFenceStatus getFenceStatus = nullptr;
  PFN_vkQueueSubmit queueSubmit = nullptr;
  PFN_vkQueueWaitIdle queueWaitIdle = nullptr;
  PFN_vkCreateCommandPool createCommandPool = nullptr;
  PFN_vkDestroyCommandPool destroyCommandPool = nullptr;
  PFN_vkAllocateCommandBuffers allocateCommandBuffers = nullptr;
  PFN_vkFreeCommandBuffers freeCommandBuffers = nullptr;
  PFN_vkResetCommandBuffer resetCommandBuffer = nullptr;
  PFN_vkBeginCommandBuffer beginCommandBuffer = nullptr;
  PFN_vkEndCommandBuffer endCommandBuffer = nullptr;
  PFN_vkCreateSemaphore createSemaphore = nullptr;
  PFN_vkDestroySemaphore destroySemaphore = nullptr;
  PFN_vkCreateFence createFence = nullptr;
  PFN_vkDestroyFence destroyFence = nullptr;
  PFN_vkWaitForFences waitForFences = nullptr;
  PFN_vkResetFences resetFences = nullptr;
  PFN_vkCreateRenderPass createRenderPass = nullptr;
  PFN_vkDestroyRenderPass destroyRenderPass = nullptr;
  PFN_vkCreateFramebuffer createFramebuffer = nullptr;
  PFN_vkDestroyFramebuffer destroyFramebuffer = nullptr;
  PFN_vkCreateImage createImage = nullptr;
  PFN_vkDestroyImage destroyImage = nullptr;
  PFN_vkGetImageMemoryRequirements getImageMemoryRequirements = nullptr;
  PFN_vkBindImageMemory bindImageMemory = nullptr;
  PFN_vkCreateImageView createImageView = nullptr;
  PFN_vkDestroyImageView destroyImageView = nullptr;
  PFN_vkCreateBuffer createBuffer = nullptr;
  PFN_vkDestroyBuffer destroyBuffer = nullptr;
  PFN_vkGetBufferMemoryRequirements getBufferMemoryRequirements = nullptr;
  PFN_vkBindBufferMemory bindBufferMemory = nullptr;
  PFN_vkAllocateMemory allocateMemory = nullptr;
  PFN_vkFreeMemory freeMemory = nullptr;
  PFN_vkMapMemory mapMemory = nullptr;
  PFN_vkUnmapMemory unmapMemory = nullptr;
  PFN_vkCreateShaderModule createShaderModule = nullptr;
  PFN_vkDestroyShaderModule destroyShaderModule = nullptr;
  PFN_vkCreatePipelineCache createPipelineCache = nullptr;
  PFN_vkDestroyPipelineCache destroyPipelineCache = nullptr;
  PFN_vkGetPipelineCacheData getPipelineCacheData = nullptr;
  PFN_vkCreateSampler createSampler = nullptr;
  PFN_vkDestroySampler destroySampler = nullptr;
  PFN_vkCreateDescriptorSetLayout createDescriptorSetLayout = nullptr;
  PFN_vkDestroyDescriptorSetLayout destroyDescriptorSetLayout = nullptr;
  PFN_vkCreatePipelineLayout createPipelineLayout = nullptr;
  PFN_vkDestroyPipelineLayout destroyPipelineLayout = nullptr;
  PFN_vkCreateGraphicsPipelines createGraphicsPipelines = nullptr;
  PFN_vkDestroyPipeline destroyPipeline = nullptr;
  PFN_vkCreateDescriptorPool createDescriptorPool = nullptr;
  PFN_vkDestroyDescriptorPool destroyDescriptorPool = nullptr;
  PFN_vkResetDescriptorPool resetDescriptorPool = nullptr;
  PFN_vkAllocateDescriptorSets allocateDescriptorSets = nullptr;
  PFN_vkUpdateDescriptorSets updateDescriptorSets = nullptr;
  PFN_vkCmdBeginRenderPass cmdBeginRenderPass = nullptr;
  PFN_vkCmdEndRenderPass cmdEndRenderPass = nullptr;
  PFN_vkCmdBindPipeline cmdBindPipeline = nullptr;
  PFN_vkCmdBindDescriptorSets cmdBindDescriptorSets = nullptr;
  PFN_vkCmdBindVertexBuffers cmdBindVertexBuffers = nullptr;
  PFN_vkCmdBindIndexBuffer cmdBindIndexBuffer = nullptr;
  PFN_vkCmdSetViewport cmdSetViewport = nullptr;
  PFN_vkCmdSetScissor cmdSetScissor = nullptr;
  PFN_vkCmdDraw cmdDraw = nullptr;
  PFN_vkCmdDrawIndexed cmdDrawIndexed = nullptr;
  PFN_vkCmdPipelineBarrier cmdPipelineBarrier = nullptr;
  PFN_vkCmdClearAttachments cmdClearAttachments = nullptr;
  PFN_vkCmdCopyImage cmdCopyImage = nullptr;
  PFN_vkCmdCopyImageToBuffer cmdCopyImageToBuffer = nullptr;
  PFN_vkCmdBlitImage cmdBlitImage = nullptr;
  PFN_vkCreateComputePipelines createComputePipelines = nullptr;
  PFN_vkCmdDispatch cmdDispatch = nullptr;
  PFN_vkCmdDispatchIndirect cmdDispatchIndirect = nullptr;
  PFN_vkCmdSetBlendConstants cmdSetBlendConstants = nullptr;
  PFN_vkCmdSetDepthBias cmdSetDepthBias = nullptr;
  PFN_vkCmdDrawIndirect cmdDrawIndirect = nullptr;
  PFN_vkCmdDrawIndexedIndirect cmdDrawIndexedIndirect = nullptr;
  PFN_vkCmdCopyBufferToImage cmdCopyBufferToImage = nullptr;
  PFN_vkCmdCopyBuffer cmdCopyBuffer = nullptr;
  PFN_vkCreateSwapchainKHR createSwapchainKHR = nullptr;
  PFN_vkDestroySwapchainKHR destroySwapchainKHR = nullptr;
  PFN_vkGetSwapchainImagesKHR getSwapchainImagesKHR = nullptr;
  PFN_vkAcquireNextImageKHR acquireNextImageKHR = nullptr;
  PFN_vkQueuePresentKHR queuePresentKHR = nullptr;

  // Optional (loaded only when advertised)

  template <typename Fn>
  bool loadGlobal(Fn &out, const char *name, bool optional = false) {
    out = reinterpret_cast<Fn>(getInstanceProcAddr(VK_NULL_HANDLE, name));
    return optional || out != nullptr;
  }

  template <typename Fn>
  bool loadInstance(VkInstance inst, Fn &out, const char *name, bool optional = false) {
    out = reinterpret_cast<Fn>(getInstanceProcAddr(inst, name));
    return optional || out != nullptr;
  }

  template <typename Fn>
  bool loadDevice(VkDevice dev, Fn &out, const char *name, bool optional = false) {
    out = reinterpret_cast<Fn>(getDeviceProcAddr(dev, name));
    return optional || out != nullptr;
  }
};

template <typename T>
class FlatHandleTable {
public:
  struct Entry {
    uint16_t first = 0;
    T second{};
  };

  Entry *find(uint16_t h) {
    if (h >= index_.size()) return end();
    const uint32_t idx = index_[h];
    return idx != kEmpty ? (entries_.data() + idx) : end();
  }
  const Entry *find(uint16_t h) const {
    if (h >= index_.size()) return end();
    const uint32_t idx = index_[h];
    return idx != kEmpty ? (entries_.data() + idx) : end();
  }
  Entry *begin() { return entries_.data(); }
  const Entry *begin() const { return entries_.data(); }
  Entry *end() { return entries_.data() + entries_.size(); }
  const Entry *end() const { return entries_.data() + entries_.size(); }

  T &at(uint16_t h) { return entries_[index_[h]].second; }
  const T &at(uint16_t h) const { return entries_[index_[h]].second; }

  T &operator[](uint16_t h) {
    if (h >= index_.size()) index_.resize(size_t(h) + 1, kEmpty);
    uint32_t &idx = index_[h];
    if (idx == kEmpty) {
      idx = static_cast<uint32_t>(entries_.size());
      entries_.push_back(Entry{h, T{}});
    }
    return entries_[idx].second;
  }

  void erase(Entry *it) {
    if (!it || it == end()) return;
    erase(it->first);
  }
  bool erase(uint16_t h) {
    if (h >= index_.size() || index_[h] == kEmpty) return false;
    const uint32_t idx = index_[h];
    index_[h] = kEmpty;
    const uint32_t last = static_cast<uint32_t>(entries_.size() - 1);
    if (idx != last) {
      entries_[idx] = std::move(entries_[last]);
      index_[entries_[idx].first] = idx;
    }
    entries_.pop_back();
    return true;
  }

  void clear() {
    entries_.clear();
    index_.clear();
  }
  size_t size() const { return entries_.size(); }
  bool empty() const { return entries_.empty(); }

private:
  static constexpr uint32_t kEmpty = UINT32_MAX;
  std::vector<uint32_t> index_;
  std::vector<Entry> entries_;
};

struct BufferAllocation {
  uint64_t lastUse = 0;
  uint64_t copyEpoch = 0;  // equals the backend's epoch while staged copies into it are queued
  VkPipelineStageFlags usedStages = 0;
  uint8_t *mapped = nullptr;
  VkBuffer buffer = VK_NULL_HANDLE;
  MemorySlice memory;
};

struct BufferResource : BufferAllocation {
  BufferAllocation spare{};
  VkDeviceSize size = 0;
  VkBufferUsageFlags usage = 0;
  uint16_t flags = 0;
  bool dynamic = false;
  bool usedAsDescriptor = false;
  uint16_t layoutHandle = 0xffff;
};

enum class PredefUniform : uint8_t {
  None = 0,
  ModelViewProj,
  ModelView,
  ViewProj,
  View,
  Proj,
  Model,
  InvView,
  InvProj,
  InvViewProj,
  InvModel,
  ViewRect,
  ViewTexel,
  AlphaRef4,
};

constexpr uint32_t predefBit(PredefUniform p) { return p == PredefUniform::None ? 0u : (1u << static_cast<uint8_t>(p)); }
constexpr uint32_t kDrawPredefMask = predefBit(PredefUniform::ModelViewProj) |
                                     predefBit(PredefUniform::ModelView) |
                                     predefBit(PredefUniform::Model) |
                                     predefBit(PredefUniform::InvModel) |
                                     predefBit(PredefUniform::AlphaRef4);
constexpr uint32_t kViewPredefMask = predefBit(PredefUniform::ViewProj) |
                                     predefBit(PredefUniform::View) |
                                     predefBit(PredefUniform::Proj) |
                                     predefBit(PredefUniform::InvView) |
                                     predefBit(PredefUniform::InvProj) |
                                     predefBit(PredefUniform::InvViewProj) |
                                     predefBit(PredefUniform::ViewRect) |
                                     predefBit(PredefUniform::ViewTexel);

PredefUniform classifyPredefUniform(std::string_view name) {
  if (name.size() < 6 || name[0] != 'u' || name[1] != '_') return PredefUniform::None;
  if (name == "u_modelViewProj") return PredefUniform::ModelViewProj;
  if (name == "u_modelView") return PredefUniform::ModelView;
  if (name == "u_viewProj") return PredefUniform::ViewProj;
  if (name == "u_view") return PredefUniform::View;
  if (name == "u_proj") return PredefUniform::Proj;
  if (name == "u_model") return PredefUniform::Model;
  if (name == "u_invView") return PredefUniform::InvView;
  if (name == "u_invProj") return PredefUniform::InvProj;
  if (name == "u_invViewProj") return PredefUniform::InvViewProj;
  if (name == "u_invModel") return PredefUniform::InvModel;
  if (name == "u_viewRect") return PredefUniform::ViewRect;
  if (name == "u_viewTexel") return PredefUniform::ViewTexel;
  if (name == "u_alphaRef4") return PredefUniform::AlphaRef4;
  return PredefUniform::None;
}

struct ResolvedUblockMember {
  PredefUniform predef = PredefUniform::None;
  uint16_t uniformHandle = 0xffffu;
};

struct ResolvedDecl {
  PredefUniform predef = PredefUniform::None;
  uint16_t uniformHandle = 0xffffu;
  uint32_t offset = 0;
  uint32_t bytes = 0;
  uint16_t count = 1;
  bgfx::UniformType::Enum baseType = bgfx::UniformType::Vec4;
};

struct FastPackOp {
  uint32_t dstOffset = 0;
  uint32_t maxBytes = 0;
  uint16_t uniformHandle = 0xffffu;
  uint16_t memberIdx = 0;
  PredefUniform predef = PredefUniform::None;
  uint8_t kind = 0;  // 0 = direct memcpy, 1 = packUniformMember fallback
};

struct ShaderResource {
  uint64_t lastUse = 0;
  Varyings varyings;
  std::vector<uint32_t> vertexWords;
  bool translated = false;
  bool usesFragCoord = false;
  bool usesDerivatives = false;
  std::vector<VertexInput> inputs;
  std::vector<Descriptor> bindings;
  VkShaderModule module = VK_NULL_HANDLE;
  ShaderStage stage = ShaderStage::Unknown;
  uint64_t blobHash = 0;
  uint32_t uniformBinding = 0;
  uint16_t uniformBufferSize = 0;
  std::vector<BgfxUniformDecl> uniforms;
  UniformBlockLayout ublock;  // empty members = no parsable block, use blob-order packing
  std::vector<uint16_t> attrIds;
  bool fromCache = false;
  // Pre-resolved uniform layout metadata (computed once at shader load; handles refreshed on table version bump).
  uint32_t predefMask = 0;
  uint32_t resolvedUboSize = 256;
  uint64_t uniformResolveVersion = 0;
  std::vector<ResolvedUblockMember> resolvedMembers;
  std::vector<ResolvedDecl> resolvedDecls;
  std::vector<FastPackOp> fastPackOps;
  std::vector<uint16_t> nonPredefUniformHandles;
  // Last packed UBO slice for this shader (reused when no inputs changed within the same frame).
  uint32_t lastUboFrameIdx = UINT32_MAX;
  uint32_t lastUboFrameGen = 0;
  uint32_t lastUboViewSeq = 0;
  uint64_t lastUboUniformVer = 0;
  uint64_t lastUboWriteSeq = 0;
  VkDeviceSize lastUboOffset = 0;
};

struct ProgramResource {
  uint64_t lastUse = 0;
  VkShaderModule linkedVertex{};
  bgfx::ShaderHandle vsh = BGFX_INVALID_HANDLE;
  bgfx::ShaderHandle fsh = BGFX_INVALID_HANDLE;
  bool valid = false;
  bool hasNonUboBindings = false;
  bool vertexSamples = false;
  VkPipelineLayout layout{};
  VkDescriptorSetLayout set{};
  VkPipeline compute{};
  std::vector<Descriptor> bindings;
  uint64_t samplerResolveVersion = 0;
  std::vector<uint16_t> samplerUniformHandles;
};

struct UniformResource {
  bool updated = false;
  bgfx::UniformType::Enum type = bgfx::UniformType::End;
  uint16_t num = 0;
  uint32_t nameGroup = UINT32_MAX;
  uint64_t writeSeq = 0;
  std::string name;
  std::vector<uint8_t> data;
};

struct TextureResource {
  uint64_t lastUse = 0;
  VkImage image = VK_NULL_HANDLE;
  MemorySlice memory;
  VkImageView view = VK_NULL_HANDLE;
  VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
  uint32_t width = 1;
  uint32_t height = 1;
  uint32_t depth = 1;
  uint32_t numMips = 1;
  uint32_t numLayers = 1;
  uint32_t mipMask = 0; // mips the game actually wrote; the rest are blitted from mip 0
  uint64_t flags = 0;
  uint32_t bgfxFormat = 67;
  bool storage = false;
  std::array<VkImageView, 16> storageViews{};
  bool cube = false, decode = false, attachment = false;
  VkFormatFeatureFlags features = 0;
  uint32_t bytesPerPixel = 4;
  bool isDepth = false;
  bool depthValid = false;
  bool stencilValid = false;
  bool vertexSampled = false;
  bool placeholder = false; // solid magenta: the game could not provide the real texture
  bool external = false;
  uintptr_t externalPtr = 0;
};

enum class SurfaceRotation : uint8_t {
  Identity = 0,
  Rotate90 = 1,
  Rotate180 = 2,
  Rotate270 = 3,
};

bool isPureRotation(VkSurfaceTransformFlagBitsKHR t) {
  return t == VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR ||
         t == VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR ||
         t == VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR ||
         t == VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR;
}

VkSurfaceTransformFlagBitsKHR choosePreTransform(VkSurfaceTransformFlagBitsKHR current,
                                                 VkSurfaceTransformFlagsKHR supported) {
  if (isPureRotation(current) && (supported & current)) return current;
  if (supported & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) return VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
  return current;
}

SurfaceRotation toSurfaceRotation(VkSurfaceTransformFlagBitsKHR t) {
  switch (t) {
    case VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR: return SurfaceRotation::Rotate90;
    case VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR: return SurfaceRotation::Rotate180;
    case VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR: return SurfaceRotation::Rotate270;
    default: return SurfaceRotation::Identity;
  }
}

bool isSwappedRotation(SurfaceRotation r) {
  return r == SurfaceRotation::Rotate90 || r == SurfaceRotation::Rotate270;
}

VkRect2D rotateRect(VkRect2D box, VkExtent2D logical, SurfaceRotation rot) {
  const int32_t x = box.offset.x;
  const int32_t y = box.offset.y;
  const uint32_t w = box.extent.width;
  const uint32_t h = box.extent.height;
  switch (rot) {
    case SurfaceRotation::Rotate90:
      return {{int32_t(logical.height) - (y + int32_t(h)), x}, {h, w}};
    case SurfaceRotation::Rotate180:
      return {{int32_t(logical.width) - (x + int32_t(w)), int32_t(logical.height) - (y + int32_t(h))}, {w, h}};
    case SurfaceRotation::Rotate270:
      return {{y, int32_t(logical.width) - (x + int32_t(w))}, {h, w}};
    case SurfaceRotation::Identity:
    default:
      return box;
  }
}

VkViewport buildViewport(float vx, float vy, float vw, float vh, VkExtent2D logical,
                         SurfaceRotation rot, bool bottomLeft) {
  float rx = vx, ry = vy, rw = vw, rh = vh;
  switch (rot) {
    case SurfaceRotation::Rotate90:
      rx = float(logical.height) - (vy + vh);
      ry = vx;
      rw = vh;
      rh = vw;
      break;
    case SurfaceRotation::Rotate180:
      rx = float(logical.width) - (vx + vw);
      ry = float(logical.height) - (vy + vh);
      break;
    case SurfaceRotation::Rotate270:
      rx = vy;
      ry = float(logical.width) - (vx + vw);
      rw = vh;
      rh = vw;
      break;
    case SurfaceRotation::Identity:
    default:
      break;
  }
  VkViewport vp{rx, ry + rh, rw, -rh, 0, 1};
  if (bottomLeft) {
    vp.y = float(logical.height) - vp.y;
    vp.height = rh;
  }
  return vp;
}

struct Target {
  VkRenderPass pass = VK_NULL_HANDLE;
  VkFramebuffer fb = VK_NULL_HANDLE;
  VkExtent2D extent{};
  VkFormat depth = VK_FORMAT_UNDEFINED;
  uint32_t colors = 0;
  VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
  bool bottomLeft = false;
  VkExtent2D logicalExtent{};
  SurfaceRotation rotation = SurfaceRotation::Identity;
};

struct OffscreenFbResource {
  uint64_t lastUse = 0;
  Target target{};
  std::vector<TextureResource> multisample;
  std::vector<bgfx::Attachment> attachments;
  std::vector<VkImageView> views;
  std::unordered_map<uint32_t, VkRenderPass> passVariants;
};

VkImageAspectFlags aspects(VkFormat f) {
  switch (f) {
  case VK_FORMAT_D24_UNORM_S8_UINT:
  case VK_FORMAT_D32_SFLOAT_S8_UINT:
    return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
  case VK_FORMAT_S8_UINT:
    return VK_IMAGE_ASPECT_STENCIL_BIT;
  case VK_FORMAT_X8_D24_UNORM_PACK32:
  case VK_FORMAT_D16_UNORM:
  case VK_FORMAT_D32_SFLOAT:
    return VK_IMAGE_ASPECT_DEPTH_BIT;
  case VK_FORMAT_UNDEFINED:
    return 0;
  default:
    return VK_IMAGE_ASPECT_COLOR_BIT;
  }
}

uint32_t mipSize(uint32_t n, unsigned mip) { return std::max(1u, n >> mip); }

struct PipelineKey {
  uint16_t program = 0;
  uint8_t rotation = 0;
  std::array<uint32_t, 5> layoutHash{};
  uint32_t independent = 0;
  uint32_t fragHeight = 0;
  uint32_t fragWidth = 0;
  uint64_t stateFlags = 0;
  uint64_t stencil = 0;
  VkRenderPass renderPass = VK_NULL_HANDLE;

  bool operator==(const PipelineKey &o) const {
    return rotation == o.rotation && fragHeight == o.fragHeight && fragWidth == o.fragWidth &&
           program == o.program && layoutHash == o.layoutHash && independent == o.independent &&
           stateFlags == o.stateFlags && stencil == o.stencil && renderPass == o.renderPass;
  }
};

struct PipelineKeyHash {
  size_t operator()(const PipelineKey &k) const noexcept {
    uint64_t h = 14695981039346656037ULL;
    auto mix = [&](uint64_t v) {
      h ^= v;
      h *= 1099511628211ULL;
    };
    mix(k.program);
    mix(k.rotation);
    for (auto h : k.layoutHash)
      mix(h);
    mix(k.independent);
    mix(k.fragHeight);
    mix(k.fragWidth);
    mix(k.stateFlags);
    mix(k.stencil);
    mix(reinterpret_cast<uintptr_t>(k.renderPass));
    return static_cast<size_t>(h);
  }
};

struct FastPipeSlot {
  PipelineKey key{};
  VkPipeline pipe = VK_NULL_HANDLE;
  bool valid = false;
};

struct FastProgDesc {
  uint64_t hash = 0;
  uint32_t gen = 0;
  uint8_t count = 0;
  VkDescriptorSet set = VK_NULL_HANDLE;
  uint64_t a[6]{};
  uint64_t b[6]{};
};

struct DescCacheEntry {
  uint64_t hash = 0;
  uint32_t gen = 0;
  VkDescriptorSet set = VK_NULL_HANDLE;
  uint16_t program = 0xffffu;
  uint8_t count = 0;
  uint64_t a[kDescCacheMaxBindings]{};
  uint64_t b[kDescCacheMaxBindings]{};
};

struct StagingSlice {
  VkDeviceSize offset = 0;
  VkDeviceSize size = 0;
  uint64_t serial = 0;  // 0 = queued, not yet submitted
};

struct PendingImageOp {
  enum class Kind : uint8_t { InitLayout, Copy, GenMips };
  Kind kind = Kind::InitLayout;
  VkImage image = VK_NULL_HANDLE;
  VkFormat format = VK_FORMAT_UNDEFINED;
  VkImageLayout targetLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  uint32_t width = 1, height = 1, depth = 1;
  uint32_t numMips = 1, numLayers = 1;
  uint32_t mipMask = 0;
  VkBuffer srcBuffer = VK_NULL_HANDLE;
  VkDeviceSize srcOffset = 0;
  uint32_t mip = 0, layer = 0, slices = 1;
  int32_t x = 0, y = 0, z = 0;
  uint32_t w = 0, h = 0;
  bool volume = false;
  VkFilter filter = VK_FILTER_NEAREST;
};

struct RetiredItem {
  uint64_t serial = 0;
  VkImage image = VK_NULL_HANDLE;
  MemorySlice memory;
  VkImageView view = VK_NULL_HANDLE;
  VkFramebuffer fb = VK_NULL_HANDLE;
  VkRenderPass pass = VK_NULL_HANDLE;
  VkPipeline pipeline = VK_NULL_HANDLE;
  VkPipelineLayout pipeLayout = VK_NULL_HANDLE;
  VkDescriptorSetLayout descLayout = VK_NULL_HANDLE;
  VkShaderModule shaderModule = VK_NULL_HANDLE;
  BufferAllocation buffer{};
};

struct CmdStateCache {
  VkPipeline pipeline = VK_NULL_HANDLE;
  VkDescriptorSet descSet = VK_NULL_HANDLE;
  VkPipelineLayout descLayout = VK_NULL_HANDLE;
  uint32_t descDynCount = 0;
  uint32_t descDynOffsets[kMaxDynamicUbosPerProgram]{};
  VkBuffer vbs[6]{};
  VkDeviceSize vbOffsets[6]{};
  VkBuffer ib = VK_NULL_HANDLE;
  VkIndexType ibType = VK_INDEX_TYPE_UINT16;
  bool ibBound = false;
  VkViewport viewport{};
  bool viewportSet = false;
  VkRect2D scissor{};
  bool scissorSet = false;
  uint32_t blendRgba = 0;
  bool blendSet = false;
  int32_t depthBias = 0;
  float biasClamp = 0.0f;
  float biasSlope = 0.0f;
  bool depthBiasSet = false;

  void reset() { *this = CmdStateCache{}; }
};

struct FrameSync {
  TextureResource sceneColor{};
  VkFramebuffer sceneFb = VK_NULL_HANDLE;
  uint64_t serial = 0;
  std::vector<BufferAllocation> retired;
  VkQueryPool timer = VK_NULL_HANDLE;
  int64_t submitted = 0;
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  VkSemaphore imageAvailable = VK_NULL_HANDLE;
  VkFence inFlight = VK_NULL_HANDLE;
  VkDescriptorPool descPool = VK_NULL_HANDLE;
  VkBuffer uboBuffer = VK_NULL_HANDLE;
  MemorySlice uboMemory;
  uint8_t *uboMapped = nullptr;
  VkDeviceSize uboOffset = 0;
  std::vector<DescCacheEntry> descCache;
  std::vector<FastProgDesc> fastDescByProg;
  uint32_t descCacheGen = 0;
  uint64_t descPoolEpoch = 0;
  uint32_t descPoolUsed = 0;
  uint32_t frameGen = 0;
};

// RenderDragon GL type tables at 0x1410db58 (1.26.70.3) and 0x14134d18 (1.26.71.1)
// put GL_UNSIGNED_SHORT before GL_SHORT. Floating inputs need *SCALED for raw integers.
bool isScaledFormat(VkFormat f) {
  switch (f) {
    case VK_FORMAT_R8_USCALED: case VK_FORMAT_R8_SSCALED: case VK_FORMAT_R8G8_USCALED:
    case VK_FORMAT_R8G8_SSCALED: case VK_FORMAT_R8G8B8A8_USCALED: case VK_FORMAT_R8G8B8A8_SSCALED:
    case VK_FORMAT_A2B10G10R10_USCALED_PACK32: case VK_FORMAT_R16_USCALED: case VK_FORMAT_R16_SSCALED:
    case VK_FORMAT_R16G16_USCALED: case VK_FORMAT_R16G16_SSCALED: case VK_FORMAT_R16G16B16A16_USCALED:
    case VK_FORMAT_R16G16B16A16_SSCALED:
      return true;
    default:
      return false;
  }
}

VkFormat rdAttribToVkFormat(uint8_t type, uint8_t num, bool normalized) {
  const uint8_t c = (num >= 1 && num <= 4) ? static_cast<uint8_t>(num - 1) : 0;
  switch (type) {
    case 0: {  // Uint8
      static constexpr VkFormat kNorm[4] = {
          VK_FORMAT_R8_UNORM, VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM};
      static constexpr VkFormat kInt[4] = {
          VK_FORMAT_R8_USCALED, VK_FORMAT_R8G8_USCALED, VK_FORMAT_R8G8B8A8_USCALED, VK_FORMAT_R8G8B8A8_USCALED};
      return normalized ? kNorm[c] : kInt[c];
    }
    case 1: {  // Int8
      static constexpr VkFormat kNorm[4] = {
          VK_FORMAT_R8_SNORM, VK_FORMAT_R8G8_SNORM, VK_FORMAT_R8G8B8A8_SNORM, VK_FORMAT_R8G8B8A8_SNORM};
      static constexpr VkFormat kInt[4] = {
          VK_FORMAT_R8_SSCALED, VK_FORMAT_R8G8_SSCALED, VK_FORMAT_R8G8B8A8_SSCALED, VK_FORMAT_R8G8B8A8_SSCALED};
      return normalized ? kNorm[c] : kInt[c];
    }
    case 2:  // Uint10
      return normalized ? VK_FORMAT_A2B10G10R10_UNORM_PACK32 : VK_FORMAT_A2B10G10R10_USCALED_PACK32;
    case 3: {  // Uint16
      static constexpr VkFormat kNorm[4] = {
          VK_FORMAT_R16_UNORM, VK_FORMAT_R16G16_UNORM, VK_FORMAT_R16G16B16A16_UNORM, VK_FORMAT_R16G16B16A16_UNORM};
      static constexpr VkFormat kInt[4] = {
          VK_FORMAT_R16_USCALED, VK_FORMAT_R16G16_USCALED, VK_FORMAT_R16G16B16A16_USCALED, VK_FORMAT_R16G16B16A16_USCALED};
      return normalized ? kNorm[c] : kInt[c];
    }
    case 4: {  // Int16
      static constexpr VkFormat kNorm[4] = {
          VK_FORMAT_R16_SNORM, VK_FORMAT_R16G16_SNORM, VK_FORMAT_R16G16B16A16_SNORM, VK_FORMAT_R16G16B16A16_SNORM};
      static constexpr VkFormat kInt[4] = {
          VK_FORMAT_R16_SSCALED, VK_FORMAT_R16G16_SSCALED, VK_FORMAT_R16G16B16A16_SSCALED, VK_FORMAT_R16G16B16A16_SSCALED};
      return normalized ? kNorm[c] : kInt[c];
    }
    case 5: {  // Half
      static constexpr VkFormat kHalf[4] = {
          VK_FORMAT_R16_SFLOAT, VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT};
      return kHalf[c];
    }
    case 6:  // Float
    default: {
      static constexpr VkFormat kFloat[4] = {
          VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32G32B32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT};
      return kFloat[c];
    }
  }
}

VkBlendFactor bgfxBlendToVk(uint32_t f) {
  switch (f) {
    case 1:  return VK_BLEND_FACTOR_ZERO;
    case 2:  return VK_BLEND_FACTOR_ONE;
    case 3:  return VK_BLEND_FACTOR_SRC_COLOR;
    case 4:  return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 5:  return VK_BLEND_FACTOR_SRC_ALPHA;
    case 6:  return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 7:  return VK_BLEND_FACTOR_DST_ALPHA;
    case 8:  return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 9:  return VK_BLEND_FACTOR_DST_COLOR;
    case 10: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 11: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case 12: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 13: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    default: return VK_BLEND_FACTOR_ONE;
  }
}

VkCompareOp bgfxDepthTestToVk(uint64_t state) {
  const uint32_t dt = static_cast<uint32_t>((state & BGFX_STATE_DEPTH_TEST_MASK) >> BGFX_STATE_DEPTH_TEST_SHIFT);
  switch (dt) {
    case 1: return VK_COMPARE_OP_LESS;
    case 2: return VK_COMPARE_OP_LESS_OR_EQUAL;
    case 3: return VK_COMPARE_OP_EQUAL;
    case 4: return VK_COMPARE_OP_GREATER_OR_EQUAL;
    case 5: return VK_COMPARE_OP_GREATER;
    case 6: return VK_COMPARE_OP_NOT_EQUAL;
    case 7: return VK_COMPARE_OP_NEVER;
    case 8: return VK_COMPARE_OP_ALWAYS;
    default: return VK_COMPARE_OP_ALWAYS;
  }
}

VkStencilOpState stencilState(uint32_t bits) {
  constexpr VkStencilOp ops[] = {VK_STENCIL_OP_ZERO,
                                 VK_STENCIL_OP_KEEP,
                                 VK_STENCIL_OP_REPLACE,
                                 VK_STENCIL_OP_INCREMENT_AND_WRAP,
                                 VK_STENCIL_OP_INCREMENT_AND_CLAMP,
                                 VK_STENCIL_OP_DECREMENT_AND_WRAP,
                                 VK_STENCIL_OP_DECREMENT_AND_CLAMP,
                                 VK_STENCIL_OP_INVERT};
  VkStencilOpState s{};
  s.failOp = ops[(bits >> 20) & 7];
  s.depthFailOp = ops[(bits >> 24) & 7];
  s.passOp = ops[(bits >> 28) & 7];
  s.compareOp = bgfxDepthTestToVk((bits >> 16) << BGFX_STATE_DEPTH_TEST_SHIFT);
  s.reference = bits & 255;
  s.compareMask = (bits >> 8) & 255;
  s.writeMask = 255;
  return s;
}

VkRect2D intersect(VkRect2D a, const uint16_t b[4]) {
  int x = std::max<int>(a.offset.x, b[0]), y = std::max<int>(a.offset.y, b[1]);
  int x1 = std::min<int>(a.offset.x + a.extent.width, b[0] + b[2]);
  int y1 = std::min<int>(a.offset.y + a.extent.height, b[1] + b[3]);
  return {{x, y}, {unsigned(std::max(0, x1 - x)), unsigned(std::max(0, y1 - y))}};
}

void mulMat4(float *__restrict out, const float *__restrict a, const float *__restrict b) {
  for (int col = 0; col < 4; ++col) {
    for (int row = 0; row < 4; ++row) {
      out[col * 4 + row] =
          a[0 * 4 + row] * b[col * 4 + 0] +
          a[1 * 4 + row] * b[col * 4 + 1] +
          a[2 * 4 + row] * b[col * 4 + 2] +
          a[3 * 4 + row] * b[col * 4 + 3];
    }
  }
}

// General 4x4 inverse (cofactor expansion); zero matrix if singular.
void invMat4(float out[16], const float m[16]) {
  float inv[16];
  inv[0] = m[5]*m[10]*m[15]-m[5]*m[11]*m[14]-m[9]*m[6]*m[15]+m[9]*m[7]*m[14]+m[13]*m[6]*m[11]-m[13]*m[7]*m[10];
  inv[4] = -m[4]*m[10]*m[15]+m[4]*m[11]*m[14]+m[8]*m[6]*m[15]-m[8]*m[7]*m[14]-m[12]*m[6]*m[11]+m[12]*m[7]*m[10];
  inv[8] = m[4]*m[9]*m[15]-m[4]*m[11]*m[13]-m[8]*m[5]*m[15]+m[8]*m[7]*m[13]+m[12]*m[5]*m[11]-m[12]*m[7]*m[9];
  inv[12] = -m[4]*m[9]*m[14]+m[4]*m[10]*m[13]+m[8]*m[5]*m[14]-m[8]*m[6]*m[13]-m[12]*m[5]*m[10]+m[12]*m[6]*m[9];
  inv[1] = -m[1]*m[10]*m[15]+m[1]*m[11]*m[14]+m[9]*m[2]*m[15]-m[9]*m[3]*m[14]-m[13]*m[2]*m[11]+m[13]*m[3]*m[10];
  inv[5] = m[0]*m[10]*m[15]-m[0]*m[11]*m[14]-m[8]*m[2]*m[15]+m[8]*m[3]*m[14]+m[12]*m[2]*m[11]-m[12]*m[3]*m[10];
  inv[9] = -m[0]*m[9]*m[15]+m[0]*m[11]*m[13]+m[8]*m[1]*m[15]-m[8]*m[3]*m[13]-m[12]*m[1]*m[11]+m[12]*m[3]*m[9];
  inv[13] = m[0]*m[9]*m[14]-m[0]*m[10]*m[13]-m[8]*m[1]*m[14]+m[8]*m[2]*m[13]+m[12]*m[1]*m[10]-m[12]*m[2]*m[9];
  inv[2] = m[1]*m[6]*m[15]-m[1]*m[7]*m[14]-m[5]*m[2]*m[15]+m[5]*m[3]*m[14]+m[13]*m[2]*m[7]-m[13]*m[3]*m[6];
  inv[6] = -m[0]*m[6]*m[15]+m[0]*m[7]*m[14]+m[4]*m[2]*m[15]-m[4]*m[3]*m[14]-m[12]*m[2]*m[7]+m[12]*m[3]*m[6];
  inv[10] = m[0]*m[5]*m[15]-m[0]*m[7]*m[13]-m[4]*m[1]*m[15]+m[4]*m[3]*m[13]+m[12]*m[1]*m[7]-m[12]*m[3]*m[5];
  inv[14] = -m[0]*m[5]*m[14]+m[0]*m[6]*m[13]+m[4]*m[1]*m[14]-m[4]*m[2]*m[13]-m[12]*m[1]*m[6]+m[12]*m[2]*m[5];
  inv[3] = -m[1]*m[6]*m[11]+m[1]*m[7]*m[10]+m[5]*m[2]*m[11]-m[5]*m[3]*m[10]-m[9]*m[2]*m[7]+m[9]*m[3]*m[6];
  inv[7] = m[0]*m[6]*m[11]-m[0]*m[7]*m[10]-m[4]*m[2]*m[11]+m[4]*m[3]*m[10]+m[8]*m[2]*m[7]-m[8]*m[3]*m[6];
  inv[11] = -m[0]*m[5]*m[11]+m[0]*m[7]*m[9]+m[4]*m[1]*m[11]-m[4]*m[3]*m[9]-m[8]*m[1]*m[7]+m[8]*m[3]*m[5];
  inv[15] = m[0]*m[5]*m[10]-m[0]*m[6]*m[9]-m[4]*m[1]*m[10]+m[4]*m[2]*m[9]+m[8]*m[1]*m[6]-m[8]*m[2]*m[5];
  const float det = m[0]*inv[0] + m[1]*inv[4] + m[2]*inv[8] + m[3]*inv[12];
  if (det == 0.0f) { std::memset(out, 0, 64); return; }
  for (int i = 0; i < 16; ++i) out[i] = inv[i] / det;
}

class RendererContextVK final : public bgfx::RendererContextI {
public:
  static constexpr uint64_t kMagic = 0x57595645524E564BULL;  // "WYVERNVK"

  RendererContextVK() = default;
  ~RendererContextVK() override { shutdown(); }

  bool isWyvernInstance() const { return magic_ == kMagic; }

  bool init(ANativeWindow *window, const WyvernCaps *capsIn) {
    WyvernCaps caps{};
    if (capsIn) caps = *capsIn;
    caps_ = caps;
    const uint32_t requiredApi = (caps.minApiVersion >= kMinRequiredVkVersion) ? caps.minApiVersion : kMinRequiredVkVersion;
    const bool wantSurface = (window != nullptr);
    const bool enableSurfaceExts = wantSurface || caps.allowLateSurface;

    // 1. Dynamically load libvulkan.so (Android) or libvulkan.so.1 (fallback).
    vk_.lib = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    if (!vk_.lib) {
      vk_.lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    }
    if (!vk_.lib) {
      const char *why = dlerror();
      setLastError(std::string("Failed to load libvulkan.so: ") + (why ? why : "unknown error"));
      return false;
    }

    vk_.getInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(vk_.lib, "vkGetInstanceProcAddr"));
    if (!vk_.getInstanceProcAddr) {
      setLastError("libvulkan.so does not export vkGetInstanceProcAddr");
      return false;
    }

    vk_.loadGlobal(vk_.enumerateInstanceVersion, "vkEnumerateInstanceVersion", true);
    if (!vk_.loadGlobal(vk_.enumerateInstanceExtensionProperties, "vkEnumerateInstanceExtensionProperties") ||
        !vk_.loadGlobal(vk_.enumerateInstanceLayerProperties, "vkEnumerateInstanceLayerProperties") ||
        !vk_.loadGlobal(vk_.createInstance, "vkCreateInstance")) {
      setLastError("Failed to resolve core global Vulkan entry points");
      return false;
    }

    if (!vk_.enumerateInstanceVersion) {
      setLastError("Vulkan loader does not export vkEnumerateInstanceVersion (loader API < 1.1; Vulkan 1.1 required)");
      return false;
    }

    uint32_t loaderVersion = 0;
    VkResult vr = vk_.enumerateInstanceVersion(&loaderVersion);
    if (vr != VK_SUCCESS) {
      setLastError(std::string("vkEnumerateInstanceVersion failed: ") + vkResultName(vr));
      return false;
    }
    if (loaderVersion < requiredApi) {
      setLastError("Vulkan loader API " + formatVkVersion(loaderVersion) + " is below required baseline " +
                   formatVkVersion(requiredApi));
      return false;
    }
    deviceInfo_.loaderApiVersion = loaderVersion;

    // 2. Inspect instance extensions & optional validation layer.
    uint32_t extCount = 0;
    vk_.enumerateInstanceExtensionProperties(nullptr, &extCount, nullptr);
    std::vector<VkExtensionProperties> instExts(extCount);
    if (extCount > 0) {
      vk_.enumerateInstanceExtensionProperties(nullptr, &extCount, instExts.data());
    }
    auto hasInstExt = [&](const char *name) {
      for (const auto &e : instExts) {
        if (std::strcmp(e.extensionName, name) == 0) return true;
      }
      return false;
    };

    std::vector<const char *> enabledInstExts;
    if (enableSurfaceExts) {
      if (!hasInstExt(VK_KHR_SURFACE_EXTENSION_NAME)) {
        if (wantSurface) {
          setLastError("Missing required Vulkan instance extension VK_KHR_surface");
          return false;
        }
      } else {
        enabledInstExts.push_back(VK_KHR_SURFACE_EXTENSION_NAME);
#if defined(__ANDROID__)
        constexpr auto platformExtension = VK_KHR_ANDROID_SURFACE_EXTENSION_NAME;
#else
        constexpr auto platformExtension = VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME;
#endif
        if (hasInstExt(platformExtension)) {
          enabledInstExts.push_back(platformExtension);
          surfaceExtsEnabled_ = true;
        } else if (wantSurface) {
          setLastError(std::string("Missing surface extension ") + platformExtension);
          return false;
        }
      }
    }

    std::vector<const char *> enabledLayers;
    if (caps.enableValidation) {
      uint32_t layerCount = 0;
      vk_.enumerateInstanceLayerProperties(&layerCount, nullptr);
      std::vector<VkLayerProperties> layers(layerCount);
      if (layerCount > 0) vk_.enumerateInstanceLayerProperties(&layerCount, layers.data());
      for (const auto &l : layers) {
        if (std::strcmp(l.layerName, "VK_LAYER_KHRONOS_validation") == 0) {
          enabledLayers.push_back("VK_LAYER_KHRONOS_validation");
          break;
        }
      }
    }

    // Request Vulkan 1.1 baseline apiVersion (safe on both 1.1 Mali-G57 and 1.3 Snapdragon).
    VkApplicationInfo appInfo{};
    appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    appInfo.pApplicationName = "Wyvern";
    appInfo.applicationVersion = VK_MAKE_API_VERSION(0, 0, 1, 0);
    appInfo.pEngineName = "Wyvern-bgfx-vk";
    appInfo.engineVersion = BGFX_API_VERSION;
    appInfo.apiVersion = VK_API_VERSION_1_1;

    VkInstanceCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &appInfo;
    ici.enabledLayerCount = static_cast<uint32_t>(enabledLayers.size());
    ici.ppEnabledLayerNames = enabledLayers.empty() ? nullptr : enabledLayers.data();
    ici.enabledExtensionCount = static_cast<uint32_t>(enabledInstExts.size());
    ici.ppEnabledExtensionNames = enabledInstExts.empty() ? nullptr : enabledInstExts.data();

    vr = vk_.createInstance(&ici, nullptr, &instance_);
    if (vr != VK_SUCCESS) {
      setLastError(std::string("vkCreateInstance failed: ") + vkResultName(vr));
      return false;
    }

    // 3. Load instance functions.
    bool ok = true;
    ok &= vk_.loadInstance(instance_, vk_.destroyInstance, "vkDestroyInstance");
    ok &= vk_.loadInstance(instance_, vk_.enumeratePhysicalDevices, "vkEnumeratePhysicalDevices");
    ok &= vk_.loadInstance(instance_, vk_.getPhysicalDeviceProperties, "vkGetPhysicalDeviceProperties");
    ok &= vk_.loadInstance(instance_, vk_.getPhysicalDeviceFeatures, "vkGetPhysicalDeviceFeatures");
    ok &= vk_.loadInstance(instance_, vk_.getPhysicalDeviceMemoryProperties, "vkGetPhysicalDeviceMemoryProperties");
    ok &= vk_.loadInstance(instance_, vk_.imageProperties, "vkGetPhysicalDeviceImageFormatProperties");
    ok &= vk_.loadInstance(instance_, vk_.getPhysicalDeviceFormatProperties, "vkGetPhysicalDeviceFormatProperties");
    ok &= vk_.loadInstance(instance_, vk_.getPhysicalDeviceQueueFamilyProperties, "vkGetPhysicalDeviceQueueFamilyProperties");
    ok &= vk_.loadInstance(instance_, vk_.enumerateDeviceExtensionProperties, "vkEnumerateDeviceExtensionProperties");
    ok &= vk_.loadInstance(instance_, vk_.createDevice, "vkCreateDevice");
    ok &= vk_.loadInstance(instance_, vk_.getDeviceProcAddr, "vkGetDeviceProcAddr");
    if (surfaceExtsEnabled_) {
      ok &= vk_.loadInstance(instance_, vk_.destroySurfaceKHR, "vkDestroySurfaceKHR");
      ok &= vk_.loadInstance(instance_, vk_.getPhysicalDeviceSurfaceSupportKHR, "vkGetPhysicalDeviceSurfaceSupportKHR");
      ok &= vk_.loadInstance(instance_, vk_.getPhysicalDeviceSurfaceCapabilitiesKHR, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
      ok &= vk_.loadInstance(instance_, vk_.getPhysicalDeviceSurfaceFormatsKHR, "vkGetPhysicalDeviceSurfaceFormatsKHR");
      ok &= vk_.loadInstance(instance_, vk_.getPhysicalDeviceSurfacePresentModesKHR, "vkGetPhysicalDeviceSurfacePresentModesKHR");
#if defined(__ANDROID__)
      ok &= vk_.loadInstance(instance_, vk_.createAndroidSurfaceKHR, "vkCreateAndroidSurfaceKHR");
#else
      ok &= vk_.loadInstance(instance_, vk_.createHeadlessSurfaceEXT, "vkCreateHeadlessSurfaceEXT");
#endif
    }
    if (!ok) {
      setLastError("Failed to resolve required Vulkan instance functions");
      return false;
    }

    // Select queues against the same surface that will be presented.
    if (wantSurface && !attachSurface(window)) return false;

    // 5. Enumerate & evaluate physical devices against Vulkan 1.1 baseline policy.
    uint32_t pdCount = 0;
    vr = vk_.enumeratePhysicalDevices(instance_, &pdCount, nullptr);
    if (vr != VK_SUCCESS || pdCount == 0) {
      setLastError("No Vulkan physical devices found (" + std::string(vkResultName(vr)) + ")");
      return false;
    }
    std::vector<VkPhysicalDevice> pds(pdCount);
    vk_.enumeratePhysicalDevices(instance_, &pdCount, pds.data());

    struct Candidate {
      uint32_t timestampBits = 0;
      VkPhysicalDevice pd = VK_NULL_HANDLE;
      VkPhysicalDeviceProperties props{};
      DeviceProbeInput probe{};
      DeviceEvalResult eval{};
      uint32_t graphicsFamily = UINT32_MAX;
      uint32_t computeFamily = UINT32_MAX;
      uint32_t presentFamily = UINT32_MAX;
    };

    Candidate best{};
    bool foundBest = false;
    std::ostringstream rejections;

    for (VkPhysicalDevice pd : pds) {
      Candidate c{};
      c.pd = pd;
      vk_.getPhysicalDeviceProperties(pd, &c.props);

      c.probe.deviceName = c.props.deviceName;
      c.probe.vendorId = c.props.vendorID;
      c.probe.deviceId = c.props.deviceID;
      c.probe.apiVersion = c.props.apiVersion;
      c.probe.driverVersion = c.props.driverVersion;
      c.probe.deviceType = static_cast<uint32_t>(c.props.deviceType);
      c.probe.requireSurface = wantSurface;

      // Queue families
      uint32_t qfCount = 0;
      vk_.getPhysicalDeviceQueueFamilyProperties(pd, &qfCount, nullptr);
      std::vector<VkQueueFamilyProperties> qfs(qfCount);
      if (qfCount > 0) vk_.getPhysicalDeviceQueueFamilyProperties(pd, &qfCount, qfs.data());

      for (uint32_t i = 0; i < qfCount; ++i) {
        const bool isGfx = (qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0;
        const bool isComp = (qfs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) != 0;
        VkBool32 canPresent = VK_FALSE;
        if (wantSurface && surface_ != VK_NULL_HANDLE) {
          vk_.getPhysicalDeviceSurfaceSupportKHR(pd, i, surface_, &canPresent);
        }

        if (isGfx && c.graphicsFamily == UINT32_MAX) {
          c.graphicsFamily = i;
        }
        if (isComp && c.computeFamily == UINT32_MAX) {
          c.computeFamily = i;
        }
        if (wantSurface && canPresent == VK_TRUE) {
          // Prefer a unified graphics+present queue family.
          if (isGfx) {
            c.graphicsFamily = i;
            c.presentFamily = i;
          } else if (c.presentFamily == UINT32_MAX) {
            c.presentFamily = i;
          }
        }
      }
      if (c.graphicsFamily != UINT32_MAX && (qfs[c.graphicsFamily].queueFlags & VK_QUEUE_COMPUTE_BIT))
        c.computeFamily = c.graphicsFamily;
      if (c.graphicsFamily != UINT32_MAX)
        c.timestampBits = qfs[c.graphicsFamily].timestampValidBits;
      c.probe.hasGraphicsQueue = (c.graphicsFamily != UINT32_MAX);
      c.probe.hasPresentQueue = (!wantSurface) || (c.presentFamily != UINT32_MAX);

      // Device extensions
      uint32_t devExtCount = 0;
      vk_.enumerateDeviceExtensionProperties(pd, nullptr, &devExtCount, nullptr);
      std::vector<VkExtensionProperties> devExts(devExtCount);
      if (devExtCount > 0) vk_.enumerateDeviceExtensionProperties(pd, nullptr, &devExtCount, devExts.data());
      auto hasDevExt = [&](const char *name) {
        for (const auto &e : devExts) {
          if (std::strcmp(e.extensionName, name) == 0) return true;
        }
        return false;
      };

      c.probe.hasSwapchainExt = hasDevExt(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
      c.probe.hasPushDescriptor = hasDevExt(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
      c.probe.hasDynamicRendering = hasDevExt("VK_KHR_dynamic_rendering") || c.props.apiVersion >= makeVkVersion(1, 3, 0);
      c.probe.hasSynchronization2 = hasDevExt("VK_KHR_synchronization2") || c.props.apiVersion >= makeVkVersion(1, 3, 0);
      c.probe.hasDepthClipControl = hasDevExt("VK_EXT_depth_clip_control");
      c.probe.hasTimelineSemaphore = hasDevExt("VK_KHR_timeline_semaphore") || c.props.apiVersion >= makeVkVersion(1, 2, 0);
      c.probe.hasDescriptorIndexing = hasDevExt("VK_EXT_descriptor_indexing") || c.props.apiVersion >= makeVkVersion(1, 2, 0);
      c.probe.hasImagelessFramebuffer = hasDevExt("VK_KHR_imageless_framebuffer") || c.props.apiVersion >= makeVkVersion(1, 2, 0);
      c.probe.hasExtendedDynamicState = hasDevExt("VK_EXT_extended_dynamic_state") || c.props.apiVersion >= makeVkVersion(1, 3, 0);

      c.eval = evaluateVulkan11Device(c.probe, requiredApi);
      if (c.eval.eligible) {
        if (!foundBest || c.eval.score > best.eval.score) {
          best = std::move(c);
          foundBest = true;
        }
      } else {
        if (rejections.tellp() > 0) rejections << "; ";
        rejections << c.eval.reason;
      }
    }

    if (!foundBest) {
      setLastError("No eligible Vulkan 1.1 device: " + rejections.str());
      return false;
    }

    physicalDevice_ = best.pd;
    timestampPeriod_ = best.props.limits.timestampPeriod;
    timestampMask_ = best.timestampBits && best.timestampBits <= 64 ? UINT64_MAX >> (64 - best.timestampBits) : 0;
    colorSamples_ = best.props.limits.framebufferColorSampleCounts;
    vk_.getPhysicalDeviceMemoryProperties(physicalDevice_, &memProps_);
    minUboAlign_ = std::max<VkDeviceSize>(16, best.props.limits.minUniformBufferOffsetAlignment);
    graphicsFamily_ = best.graphicsFamily;
    computeFamily_ = best.computeFamily;
    presentFamily_ = wantSurface ? best.presentFamily : best.graphicsFamily;

    // Resolve capability tier (Tier 1 floor .. Tier 3 ceiling).
    const WyvernTierFlags tierFlags = resolveCapabilityTier(best.probe, caps.maxTier);
    caps_.activeTier = tierFlags.tier;
    caps_.useClassicRenderPass = tierFlags.classicRenderPass;
    caps_.usePipelineCache = tierFlags.pipelineCache;
    quirks_ = caps.forceArmQuirks ? gpuQuirksFor(kVendorArm, 0)
                                  : gpuQuirksFor(best.props.vendorID, best.props.driverVersion);
    caps_.disableMsaa = tierFlags.disableMsaa && caps.disableMsaa;
    caps_.useTimelineSemaphore = tierFlags.timelineSemaphore;
    caps_.useDescriptorIndexing = tierFlags.descriptorIndexing;
    caps_.useImagelessFramebuffer = tierFlags.imagelessFramebuffer;
    caps_.useDynamicRendering = tierFlags.dynamicRendering;
    caps_.useSynchronization2 = tierFlags.synchronization2;
    caps_.usePushDescriptor = tierFlags.pushDescriptor;
    caps_.useExtendedDynamicState = tierFlags.extendedDynamicState;

    // Fill WyvernDeviceInfo
    std::snprintf(deviceInfo_.deviceName, sizeof(deviceInfo_.deviceName), "%s", best.props.deviceName);
    deviceInfo_.vendorId = best.props.vendorID;
    deviceInfo_.deviceId = best.props.deviceID;
    deviceInfo_.apiVersion = best.props.apiVersion;
    deviceInfo_.driverVersion = best.props.driverVersion;
    deviceInfo_.compute = graphicsFamily_ == computeFamily_;
    deviceInfo_.graphicsQueueFamily = graphicsFamily_;
    deviceInfo_.computeQueueFamily = computeFamily_;
    deviceInfo_.presentQueueFamily = presentFamily_;
    deviceInfo_.headless = !wantSurface;
    deviceInfo_.activeTier = tierFlags.tier;
    deviceInfo_.maxImageDimension2D = best.props.limits.maxImageDimension2D;
    deviceInfo_.maxFramebufferColorAttachments =
        std::clamp<uint32_t>(best.props.limits.maxColorAttachments, 1u, 8u);
    deviceInfo_.hasPushDescriptor = best.probe.hasPushDescriptor;
    deviceInfo_.hasDynamicRendering = best.probe.hasDynamicRendering;
    deviceInfo_.hasSynchronization2 = best.probe.hasSynchronization2;
    deviceInfo_.hasDepthClipControl = best.probe.hasDepthClipControl;
    deviceInfo_.hasTimelineSemaphore = best.probe.hasTimelineSemaphore;
    deviceInfo_.hasDescriptorIndexing = best.probe.hasDescriptorIndexing;
    deviceInfo_.hasImagelessFramebuffer = best.probe.hasImagelessFramebuffer;
    deviceInfo_.hasExtendedDynamicState = best.probe.hasExtendedDynamicState;

    const std::string drvId =
        makeDriverId(best.props.vendorID, best.props.deviceID, best.props.driverVersion, best.props.apiVersion);
    std::snprintf(deviceInfo_.driverId, sizeof(deviceInfo_.driverId), "%s", drvId.c_str());

    if (caps.shaderCacheDir && caps.shaderCacheDir[0] != '\0') {
      shaderCache_.configure(caps.shaderCacheDir, drvId);
      pipelineCachePath_ = std::string(caps.shaderCacheDir) + "/pipeline_cache_" + drvId + ".bin";
    }

    // 6. Create VkDevice (only enabling VK_KHR_swapchain when surface is active/allowed, and optional Tier 3 push_descriptor).
    float queuePriority = 1.0f;
    std::vector<VkDeviceQueueCreateInfo> queueInfos;
    VkDeviceQueueCreateInfo gfxQ{};
    gfxQ.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    gfxQ.queueFamilyIndex = graphicsFamily_;
    gfxQ.queueCount = 1;
    gfxQ.pQueuePriorities = &queuePriority;
    queueInfos.push_back(gfxQ);

    if (wantSurface && presentFamily_ != graphicsFamily_) {
      VkDeviceQueueCreateInfo presQ{};
      presQ.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
      presQ.queueFamilyIndex = presentFamily_;
      presQ.queueCount = 1;
      presQ.pQueuePriorities = &queuePriority;
      queueInfos.push_back(presQ);
    }

    std::vector<const char *> enabledDevExts;
    swapchainExtEnabled_ = false;
    if (surfaceExtsEnabled_ && best.probe.hasSwapchainExt) {
      enabledDevExts.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
      swapchainExtEnabled_ = true;
    } else if (wantSurface) {
      setLastError("Missing required device extension VK_KHR_swapchain");
      return false;
    }

    VkPhysicalDeviceFeatures enabledFeatures{}, available{};
    vk_.getPhysicalDeviceFeatures(physicalDevice_, &available);
    enabledFeatures.textureCompressionETC2 = available.textureCompressionETC2;
    enabledFeatures.textureCompressionASTC_LDR = available.textureCompressionASTC_LDR;
    enabledFeatures.textureCompressionBC = available.textureCompressionBC;
    deviceInfo_.independentBlend = enabledFeatures.independentBlend = available.independentBlend;
    biasClamp_ = enabledFeatures.depthBiasClamp = available.depthBiasClamp;
    enabledFeatures.drawIndirectFirstInstance = available.drawIndirectFirstInstance;
    // robustBufferAccess costs measurable bandwidth/ALU on Mali; off by default, WYVERN_VK_ROBUST=1 re-enables.
    const char *robustEnv = std::getenv("WYVERN_VK_ROBUST");
    enabledFeatures.robustBufferAccess = available.robustBufferAccess && robustEnv && *robustEnv == '1';
    logInfo(std::string("robustBufferAccess ") + (enabledFeatures.robustBufferAccess ? "ON" : "OFF") +
            " (set WYVERN_VK_ROBUST=1 to enable)");
    enabledFeatures.fragmentStoresAndAtomics = available.fragmentStoresAndAtomics;
    enabledFeatures.vertexPipelineStoresAndAtomics = available.vertexPipelineStoresAndAtomics;
    enabledFeatures.imageCubeArray = available.imageCubeArray;
    cubeArrays_ = available.imageCubeArray;
    limits_ = best.props.limits;
    for (unsigned i = 0; i < std::size(formats); ++i) {
      const auto &f = formats[i];
      if (!f.bytes) continue;
      const bool enabled = i < 7    ? available.textureCompressionBC
                           : i < 11 ? available.textureCompressionETC2
                           : i < 34 ? available.textureCompressionASTC_LDR
                                    : true;
      auto query = [&](VkFormat fmt) -> VkFormatFeatureFlags {
        VkFormatProperties props{};
        if (fmt && enabled) vk_.getPhysicalDeviceFormatProperties(physicalDevice_, fmt, &props);
        constexpr auto need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
                              VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
        return (props.optimalTilingFeatures & need) == need ? props.optimalTilingFeatures : 0;
      };
      auto bits = formatBits_[i][0] = query(f.linear);
      formatBits_[i][1] = query(f.srgb);
      bool decode = i == 61 || i == 35 || (caps_.decodeRgba && i < 34);
      if (!bits && !decode) continue;
      uint16_t mask = BGFX_CAPS_FORMAT_TEXTURE_2D | BGFX_CAPS_FORMAT_TEXTURE_CUBE;
      if (!bits) mask |= BGFX_CAPS_FORMAT_TEXTURE_2D_EMULATED;
      if (formatBits_[i][1] || (decode && f.srgb))
        mask |= BGFX_CAPS_FORMAT_TEXTURE_2D_SRGB | BGFX_CAPS_FORMAT_TEXTURE_CUBE_SRGB;
      if (i >= 35 && i < 84) mask |= BGFX_CAPS_FORMAT_TEXTURE_3D;
      if (bits & (VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT))
        mask |= BGFX_CAPS_FORMAT_TEXTURE_FRAMEBUFFER;
      if ((bits & VK_FORMAT_FEATURE_BLIT_SRC_BIT) && (bits & VK_FORMAT_FEATURE_BLIT_DST_BIT) && i < 84)
        mask |= BGFX_CAPS_FORMAT_TEXTURE_MIP_AUTOGEN;
      if (deviceInfo_.compute && (bits & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT))
        mask |= BGFX_CAPS_FORMAT_TEXTURE_IMAGE;
      deviceInfo_.textureCaps[i] = mask;
    }
    if (!(deviceInfo_.textureCaps[67] & BGFX_CAPS_FORMAT_TEXTURE_FRAMEBUFFER)) {
      const std::string why = std::string("RGBA8 framebuffer unsupported on ") + deviceInfo_.deviceName +
                              ": optimal features 0x" + std::to_string(unsigned(formatBits_[67][0])) +
                              " (need sampled+transfer src/dst+color attachment)";
      logInfo(why);
      setLastError(why);
      return false;
    }
    VkDeviceCreateInfo dci{};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = static_cast<uint32_t>(queueInfos.size());
    dci.pQueueCreateInfos = queueInfos.data();
    dci.enabledExtensionCount = static_cast<uint32_t>(enabledDevExts.size());
    dci.ppEnabledExtensionNames = enabledDevExts.empty() ? nullptr : enabledDevExts.data();
    dci.pEnabledFeatures = &enabledFeatures;

    vr = vk_.createDevice(physicalDevice_, &dci, nullptr, &device_);
    if (vr != VK_SUCCESS) {
      setLastError(std::string("vkCreateDevice failed on ") + deviceInfo_.deviceName + ": " + vkResultName(vr));
      return false;
    }

    // 7. Load device functions.
    ok = true;
    ok &= vk_.loadDevice(device_, vk_.destroyDevice, "vkDestroyDevice");
    ok &= vk_.loadDevice(device_, vk_.getDeviceQueue, "vkGetDeviceQueue");
    ok &= vk_.loadDevice(device_, vk_.deviceWaitIdle, "vkDeviceWaitIdle");
    vk_.loadDevice(device_, vk_.createQueryPool, "vkCreateQueryPool", true);
    vk_.loadDevice(device_, vk_.destroyQueryPool, "vkDestroyQueryPool", true);
    vk_.loadDevice(device_, vk_.getQueryPoolResults, "vkGetQueryPoolResults", true);
    vk_.loadDevice(device_, vk_.cmdResetQueryPool, "vkCmdResetQueryPool", true);
    vk_.loadDevice(device_, vk_.cmdWriteTimestamp, "vkCmdWriteTimestamp", true);
    vk_.loadDevice(device_, vk_.getFenceStatus, "vkGetFenceStatus", true);
    ok &= vk_.loadDevice(device_, vk_.queueSubmit, "vkQueueSubmit");
    ok &= vk_.loadDevice(device_, vk_.queueWaitIdle, "vkQueueWaitIdle");
    ok &= vk_.loadDevice(device_, vk_.createCommandPool, "vkCreateCommandPool");
    ok &= vk_.loadDevice(device_, vk_.destroyCommandPool, "vkDestroyCommandPool");
    ok &= vk_.loadDevice(device_, vk_.allocateCommandBuffers, "vkAllocateCommandBuffers");
    ok &= vk_.loadDevice(device_, vk_.freeCommandBuffers, "vkFreeCommandBuffers");
    ok &= vk_.loadDevice(device_, vk_.resetCommandBuffer, "vkResetCommandBuffer");
    ok &= vk_.loadDevice(device_, vk_.beginCommandBuffer, "vkBeginCommandBuffer");
    ok &= vk_.loadDevice(device_, vk_.endCommandBuffer, "vkEndCommandBuffer");
    ok &= vk_.loadDevice(device_, vk_.createSemaphore, "vkCreateSemaphore");
    ok &= vk_.loadDevice(device_, vk_.destroySemaphore, "vkDestroySemaphore");
    ok &= vk_.loadDevice(device_, vk_.createFence, "vkCreateFence");
    ok &= vk_.loadDevice(device_, vk_.destroyFence, "vkDestroyFence");
    ok &= vk_.loadDevice(device_, vk_.waitForFences, "vkWaitForFences");
    ok &= vk_.loadDevice(device_, vk_.resetFences, "vkResetFences");
    ok &= vk_.loadDevice(device_, vk_.createRenderPass, "vkCreateRenderPass");
    ok &= vk_.loadDevice(device_, vk_.destroyRenderPass, "vkDestroyRenderPass");
    ok &= vk_.loadDevice(device_, vk_.createFramebuffer, "vkCreateFramebuffer");
    ok &= vk_.loadDevice(device_, vk_.destroyFramebuffer, "vkDestroyFramebuffer");
    ok &= vk_.loadDevice(device_, vk_.createImage, "vkCreateImage");
    ok &= vk_.loadDevice(device_, vk_.destroyImage, "vkDestroyImage");
    ok &= vk_.loadDevice(device_, vk_.getImageMemoryRequirements, "vkGetImageMemoryRequirements");
    ok &= vk_.loadDevice(device_, vk_.bindImageMemory, "vkBindImageMemory");
    ok &= vk_.loadDevice(device_, vk_.createImageView, "vkCreateImageView");
    ok &= vk_.loadDevice(device_, vk_.destroyImageView, "vkDestroyImageView");
    ok &= vk_.loadDevice(device_, vk_.createBuffer, "vkCreateBuffer");
    ok &= vk_.loadDevice(device_, vk_.destroyBuffer, "vkDestroyBuffer");
    ok &= vk_.loadDevice(device_, vk_.getBufferMemoryRequirements, "vkGetBufferMemoryRequirements");
    ok &= vk_.loadDevice(device_, vk_.bindBufferMemory, "vkBindBufferMemory");
    ok &= vk_.loadDevice(device_, vk_.allocateMemory, "vkAllocateMemory");
    ok &= vk_.loadDevice(device_, vk_.freeMemory, "vkFreeMemory");
    ok &= vk_.loadDevice(device_, vk_.mapMemory, "vkMapMemory");
    ok &= vk_.loadDevice(device_, vk_.unmapMemory, "vkUnmapMemory");
    ok &= vk_.loadDevice(device_, vk_.createShaderModule, "vkCreateShaderModule");
    ok &= vk_.loadDevice(device_, vk_.destroyShaderModule, "vkDestroyShaderModule");
    ok &= vk_.loadDevice(device_, vk_.createPipelineCache, "vkCreatePipelineCache");
    ok &= vk_.loadDevice(device_, vk_.destroyPipelineCache, "vkDestroyPipelineCache");
    ok &= vk_.loadDevice(device_, vk_.getPipelineCacheData, "vkGetPipelineCacheData");
    ok &= vk_.loadDevice(device_, vk_.createSampler, "vkCreateSampler");
    ok &= vk_.loadDevice(device_, vk_.destroySampler, "vkDestroySampler");
    ok &= vk_.loadDevice(device_, vk_.createDescriptorSetLayout, "vkCreateDescriptorSetLayout");
    ok &= vk_.loadDevice(device_, vk_.destroyDescriptorSetLayout, "vkDestroyDescriptorSetLayout");
    ok &= vk_.loadDevice(device_, vk_.createPipelineLayout, "vkCreatePipelineLayout");
    ok &= vk_.loadDevice(device_, vk_.destroyPipelineLayout, "vkDestroyPipelineLayout");
    ok &= vk_.loadDevice(device_, vk_.createGraphicsPipelines, "vkCreateGraphicsPipelines");
    ok &= vk_.loadDevice(device_, vk_.destroyPipeline, "vkDestroyPipeline");
    ok &= vk_.loadDevice(device_, vk_.createDescriptorPool, "vkCreateDescriptorPool");
    ok &= vk_.loadDevice(device_, vk_.destroyDescriptorPool, "vkDestroyDescriptorPool");
    ok &= vk_.loadDevice(device_, vk_.resetDescriptorPool, "vkResetDescriptorPool");
    ok &= vk_.loadDevice(device_, vk_.allocateDescriptorSets, "vkAllocateDescriptorSets");
    ok &= vk_.loadDevice(device_, vk_.updateDescriptorSets, "vkUpdateDescriptorSets");
    ok &= vk_.loadDevice(device_, vk_.cmdBeginRenderPass, "vkCmdBeginRenderPass");
    ok &= vk_.loadDevice(device_, vk_.cmdEndRenderPass, "vkCmdEndRenderPass");
    ok &= vk_.loadDevice(device_, vk_.cmdBindPipeline, "vkCmdBindPipeline");
    ok &= vk_.loadDevice(device_, vk_.cmdBindDescriptorSets, "vkCmdBindDescriptorSets");
    ok &= vk_.loadDevice(device_, vk_.cmdBindVertexBuffers, "vkCmdBindVertexBuffers");
    ok &= vk_.loadDevice(device_, vk_.cmdBindIndexBuffer, "vkCmdBindIndexBuffer");
    ok &= vk_.loadDevice(device_, vk_.cmdSetViewport, "vkCmdSetViewport");
    ok &= vk_.loadDevice(device_, vk_.cmdSetScissor, "vkCmdSetScissor");
    ok &= vk_.loadDevice(device_, vk_.cmdDraw, "vkCmdDraw");
    ok &= vk_.loadDevice(device_, vk_.cmdDrawIndexed, "vkCmdDrawIndexed");
    ok &= vk_.loadDevice(device_, vk_.cmdPipelineBarrier, "vkCmdPipelineBarrier");
    ok &= vk_.loadDevice(device_, vk_.cmdClearAttachments, "vkCmdClearAttachments");
    ok &= vk_.loadDevice(device_, vk_.cmdCopyImage, "vkCmdCopyImage");
    ok &= vk_.loadDevice(device_, vk_.cmdCopyImageToBuffer, "vkCmdCopyImageToBuffer");
    ok &= vk_.loadDevice(device_, vk_.cmdBlitImage, "vkCmdBlitImage");
    ok &= vk_.loadDevice(device_, vk_.createComputePipelines, "vkCreateComputePipelines");
    ok &= vk_.loadDevice(device_, vk_.cmdDispatch, "vkCmdDispatch");
    ok &= vk_.loadDevice(device_, vk_.cmdDispatchIndirect, "vkCmdDispatchIndirect");
    ok &= vk_.loadDevice(device_, vk_.cmdSetBlendConstants, "vkCmdSetBlendConstants");
    ok &= vk_.loadDevice(device_, vk_.cmdSetDepthBias, "vkCmdSetDepthBias");
    ok &= vk_.loadDevice(device_, vk_.cmdDrawIndirect, "vkCmdDrawIndirect");
    ok &= vk_.loadDevice(device_, vk_.cmdDrawIndexedIndirect, "vkCmdDrawIndexedIndirect");
    ok &= vk_.loadDevice(device_, vk_.cmdCopyBufferToImage, "vkCmdCopyBufferToImage");
    ok &= vk_.loadDevice(device_, vk_.cmdCopyBuffer, "vkCmdCopyBuffer");
    if (swapchainExtEnabled_) {
      ok &= vk_.loadDevice(device_, vk_.createSwapchainKHR, "vkCreateSwapchainKHR");
      ok &= vk_.loadDevice(device_, vk_.destroySwapchainKHR, "vkDestroySwapchainKHR");
      ok &= vk_.loadDevice(device_, vk_.getSwapchainImagesKHR, "vkGetSwapchainImagesKHR");
      ok &= vk_.loadDevice(device_, vk_.acquireNextImageKHR, "vkAcquireNextImageKHR");
      ok &= vk_.loadDevice(device_, vk_.queuePresentKHR, "vkQueuePresentKHR");
    }
    if (!ok) {
      setLastError("Failed to resolve required Vulkan 1.1 device functions");
      return false;
    }

    vk_.getDeviceQueue(device_, graphicsFamily_, 0, &graphicsQueue_);
    vk_.getDeviceQueue(device_, presentFamily_, 0, &presentQueue_);

    // 8. Command pool, pipeline cache, and per-frame sync primitives.
    VkCommandPoolCreateInfo cpci{};
    cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex = graphicsFamily_;
    vr = vk_.createCommandPool(device_, &cpci, nullptr, &commandPool_);
    if (vr != VK_SUCCESS) {
      setLastError(std::string("vkCreateCommandPool failed: ") + vkResultName(vr));
      return false;
    }

    // Load optional persistent pipeline cache from disk.
    std::vector<uint8_t> initialPipelineCache;
    if (!pipelineCachePath_.empty()) {
      std::ifstream in(pipelineCachePath_, std::ios::binary | std::ios::ate);
      if (in.is_open()) {
        const auto sz = in.tellg();
        if (sz > 32 && sz < 64 * 1024 * 1024) {
          initialPipelineCache.resize(static_cast<size_t>(sz));
          in.seekg(0);
          if (!in.read(reinterpret_cast<char *>(initialPipelineCache.data()), sz)) {
            initialPipelineCache.clear();
          }
        }
      }
    }

    VkPipelineCacheCreateInfo pcci{};
    pcci.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
    pcci.initialDataSize = initialPipelineCache.size();
    pcci.pInitialData = initialPipelineCache.empty() ? nullptr : initialPipelineCache.data();
    vk_.createPipelineCache(device_, &pcci, nullptr, &pipelineCache_);

    if (!createDefaultSampler() || !createFallbackTexture()) {
      return false;
    }

    VkCommandBufferAllocateInfo cbai{};
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = commandPool_;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;

    VkSemaphoreCreateInfo smci{};
    smci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;

    VkFenceCreateInfo fci{};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;

    std::array<VkDescriptorPoolSize, 4> poolSizes{};
    poolSizes[2] = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kMaxDescriptorSetsPerFrame * 4};
    poolSizes[3] = {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, kMaxDescriptorSetsPerFrame * 4};
    poolSizes[0] = {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, kMaxDescriptorSetsPerFrame * 2};
    poolSizes[1] = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kMaxDescriptorSetsPerFrame * (kMaxVsSamplers + kMaxFsSamplers)};
    VkDescriptorPoolCreateInfo dpci{};
    dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpci.maxSets = kMaxDescriptorSetsPerFrame;
    dpci.poolSizeCount = static_cast<uint32_t>(poolSizes.size());
    dpci.pPoolSizes = poolSizes.data();

    for (uint32_t i = 0; i < kMaxFramesInFlight; ++i) {
      if (vk_.allocateCommandBuffers(device_, &cbai, &frames_[i].cmd) != VK_SUCCESS ||
          vk_.createSemaphore(device_, &smci, nullptr, &frames_[i].imageAvailable) != VK_SUCCESS ||
          vk_.createFence(device_, &fci, nullptr, &frames_[i].inFlight) != VK_SUCCESS ||
          vk_.createDescriptorPool(device_, &dpci, nullptr, &frames_[i].descPool) != VK_SUCCESS) {
        setLastError("Failed to allocate per-frame Vulkan 1.1 command buffers, sync objects, or descriptor pools");
        return false;
      }
      if (caps_.gpuTime && timestampMask_ && timestampPeriod_ > 0 && vk_.createQueryPool &&
          vk_.destroyQueryPool && vk_.getQueryPoolResults && vk_.cmdResetQueryPool && vk_.cmdWriteTimestamp) {
        VkQueryPoolCreateInfo info{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        info.queryType = VK_QUERY_TYPE_TIMESTAMP;
        info.queryCount = 2;
        if (vk_.createQueryPool(device_, &info, nullptr, &frames_[i].timer) != VK_SUCCESS)
          frames_[i].timer = VK_NULL_HANDLE;
      }
      BufferResource ubo{};
      if (!createHostVisibleBuffer(kFrameUboCapacity, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, 0, true, nullptr, ubo)) {
        return false;
      }
      frames_[i].uboBuffer = ubo.buffer;
      frames_[i].uboMemory = ubo.memory;
      frames_[i].uboMapped = ubo.mapped;
      frames_[i].uboOffset = 0;
      frames_[i].descCache.resize(kDescCacheCapacity);
      frames_[i].descCacheGen = 0;
    }
    const float zeros[4] = {};
    if (!createHostVisibleBuffer(sizeof(zeros), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, 0, false, zeros, zeroVertex_))
      return false;

    // 9. Create swapchain + render pass + framebuffers if windowed.
    if (wantSurface) {
      const SwapchainCreateResult sr = createSwapchainResources(caps.width, caps.height);
      if (sr != SwapchainCreateResult::Ok) {
        if (sr == SwapchainCreateResult::SurfaceLost && !surfaceLostDetail_.empty()) {
          setLastError(surfaceLostDetail_);
        }
        return false;
      }
    }

    logInfo(std::string("Initialized Vulkan backend on ") + deviceInfo_.deviceName + " (API " +
            formatVkVersion(deviceInfo_.apiVersion) + ", headless=" + (deviceInfo_.headless ? "true" : "false") +
            ", " + formatCapabilityTier(tierFlags) + ")");
    return true;
  }

  void getDeviceInfo(WyvernDeviceInfo &out) const { out = deviceInfo_; }
  void getActiveCaps(WyvernCaps &out) const { out = caps_; }
  ANativeWindow *window() const { return swapchain_ ? window_ : nullptr; }
  bool hasSwapchain() const { return swapchain_ != VK_NULL_HANDLE; }
  bool isRecoveringSurface() const { return surfaceLostActive_; }
  ShaderCacheStats getShaderCacheStats() const { return shaderCache_.stats(); }

  bool attachSurface(ANativeWindow *window) {
    if (window != window_) {
      ANativeWindow_acquire(window);
      if (window_) ANativeWindow_release(window_);
      window_ = window;
    }
#if defined(__ANDROID__)
    VkAndroidSurfaceCreateInfoKHR sci{VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR};
    sci.window = window_;
    const VkResult vr = vk_.createAndroidSurfaceKHR(instance_, &sci, nullptr, &surface_);
#else
    VkHeadlessSurfaceCreateInfoEXT sci{VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT};
    const auto vr = window_->available ? vk_.createHeadlessSurfaceEXT(instance_, &sci, nullptr, &surface_)
                                       : VK_ERROR_SURFACE_LOST_KHR;
#endif
    if (vr == VK_SUCCESS) return true;
    surface_ = VK_NULL_HANDLE;
    surfaceLostDetail_ = std::string("Surface creation failed: ") + vkResultName(vr);
    if (!device_) setLastError(surfaceLostDetail_);
    return false;
  }

  // Keep one strong reference even while disconnected. RenderDragon may
  // publish the old address through slot 10 after Android drops its last ref.
  // Only attachSurface (on replacement) or shutdown releases this pin.
  void detachSurface() {
    vk_.deviceWaitIdle(device_);
    completedSerial_ = std::max(completedSerial_, nextSerial_ > 1 ? nextSerial_ - 1 : 0);
    reapRetired(completedSerial_);
    reclaimStaging(completedSerial_);
    pendingPresent_ = false;
    destroySwapchainResources();
    if (surface_) {
      vk_.destroySurfaceKHR(instance_, surface_, nullptr);
      surface_ = VK_NULL_HANDLE;
    }
    deviceInfo_.headless = true;
    deviceInfo_.swapchainWidth = deviceInfo_.swapchainHeight = 0;
    deviceInfo_.swapchainPhysicalWidth = deviceInfo_.swapchainPhysicalHeight = 0;
    deviceInfo_.swapchainPreTransform = 0;
    deviceInfo_.swapchainImageCount = deviceInfo_.swapchainFormat = 0;
    logicalExtent_ = {0, 0};
    swapchainExtent_ = {0, 0};
    swapchainPreTransform_ = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    swapchainRotation_ = SurfaceRotation::Identity;
    swapchainTransferSrc_ = false;
    lastSwapchainImageValid_ = false;
  }

  bool suspend() {
    if (!device_) return false;
    savePipelineCacheToDisk();  // app may be killed while backgrounded
    detachSurface();
    surfaceLostActive_ = false;
    surfaceLostAttempts_ = 0;
    surfaceLostDetail_.clear();
    return true;
  }

  bool currentWindow() const {
    return !caps_.readNativeWindow || caps_.readNativeWindow(caps_.windowProviderContext) == window_;
  }

  bool uploadTransient(bool index, uint16_t handle, const void *data, uint32_t bytes) {
    auto &map = index ? indexBuffers_ : vertexBuffers_;
    auto it = map.find(handle);
    return it != map.end() && uploadToBuffer(it->second, 0, bytes, data, true);
  }

  void createStorageBuffer(uint16_t handle, uint32_t size, uint32_t /*stride*/, uint16_t flags) {
    if (handle == 0xffffu || size == 0) return;
    destroyBufferEntry(storageBuffers_, handle);
    BufferResource buf{};
    if (createHostVisibleBuffer(size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, flags, true, nullptr, buf)) {
      storageBuffers_[handle] = buf;
    }
  }

  void updateStorageBuffer(uint16_t handle, uint32_t offset, const void *data, uint32_t size) {
    if (handle == 0xffffu || !data || size == 0) return;
    auto it = storageBuffers_.find(handle);
    if (it == storageBuffers_.end()) return;
    if (!uploadToBuffer(it->second, offset, size, data)) reject("storage buffer update failed");
  }

  void destroyStorageBuffer(uint16_t handle) {
    if (handle == 0xffffu) return;
    destroyBufferEntry(storageBuffers_, handle);
  }

  void registerRdVertexLayout(uint16_t handle, const WyvernRdVertexLayout &layout) {
    if (handle == 0xffffu) return;
    rdVertexLayouts_[handle] = layout;
  }

  static int64_t clockNs() {
    using namespace std::chrono;
    return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
  }

  void pollTiming() {
    if (!vk_.getFenceStatus) return;
    for (auto &fs : frames_) {
      const bool needWallTime = caps_.gpuTime && fs.submitted && !fs.timer;
      if (fs.serial <= completedSerial_ && !needWallTime) continue;
      if (vk_.getFenceStatus(device_, fs.inFlight) != VK_SUCCESS) continue;
      completedSerial_ = std::max(completedSerial_, fs.serial);
      if (needWallTime) {
        caps_.gpuTime(clockNs() - fs.submitted, true);
        fs.submitted = 0;
      }
    }
  }

  void recordFpsOverlay(VkCommandBuffer cmd) {
    if (!caps_.fpsOverlay || logicalExtent_.width == 0 || logicalExtent_.height == 0) return;
    WyvernOverlayRect box{};
    WyvernOverlayRect segs[32]{};
    const uint32_t count = caps_.fpsOverlay(logicalExtent_.width, logicalExtent_.height, &box, segs, 32);
    if (count == 0) return;

    auto toClearRect = [&](const WyvernOverlayRect &r, VkClearRect &out) -> bool {
      if (r.x < 0 || r.y < 0 || r.w <= 0 || r.h <= 0) return false;
      const uint32_t x = static_cast<uint32_t>(r.x);
      const uint32_t y = static_cast<uint32_t>(r.y);
      const uint32_t w = static_cast<uint32_t>(r.w);
      const uint32_t h = static_cast<uint32_t>(r.h);
      if (x >= logicalExtent_.width || y >= logicalExtent_.height) return false;
      const uint32_t cw = std::min(w, logicalExtent_.width - x);
      const uint32_t ch = std::min(h, logicalExtent_.height - y);
      if (cw == 0 || ch == 0) return false;
      const VkRect2D logicalRect{{static_cast<int32_t>(x), static_cast<int32_t>(y)}, {cw, ch}};
      out.rect = rotateRect(logicalRect, logicalExtent_, swapchainRotation_);
      out.baseArrayLayer = 0;
      out.layerCount = 1;
      return true;
    };

    VkClearRect bgRect{};
    if (toClearRect(box, bgRect)) {
      VkClearAttachment bgClear{};
      bgClear.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      bgClear.colorAttachment = 0;
      bgClear.clearValue.color.float32[0] = 0.02f;
      bgClear.clearValue.color.float32[1] = 0.02f;
      bgClear.clearValue.color.float32[2] = 0.03f;
      bgClear.clearValue.color.float32[3] = 1.0f;
      vk_.cmdClearAttachments(cmd, 1, &bgClear, 1, &bgRect);
    }

    VkClearRect fgRects[32]{};
    uint32_t fgCount = 0;
    for (uint32_t i = 0; i < count && i < 32; ++i) {
      if (toClearRect(segs[i], fgRects[fgCount])) ++fgCount;
    }
    if (fgCount > 0) {
      VkClearAttachment fgClear{};
      fgClear.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      fgClear.colorAttachment = 0;
      fgClear.clearValue.color.float32[0] = 1.0f;
      fgClear.clearValue.color.float32[1] = 1.0f;
      fgClear.clearValue.color.float32[2] = 1.0f;
      fgClear.clearValue.color.float32[3] = 1.0f;
      vk_.cmdClearAttachments(cmd, 1, &fgClear, fgCount, fgRects);
    }
  }

  WyvernDrawStats takeDrawStats() {
    // Once-per-second view of the distance/fog inputs terrain and clouds depend on.
    std::string fog;
    for (const char *name : {"FogAndDistanceControl", "FogColor", "ViewPositionAndTime", "RenderChunkFogAlpha"}) {
      const uint16_t uh = findUniformHandleByName(name);
      if (uh == 0xffffu) continue;
      auto uit = uniforms_.find(uh);
      if (uit == uniforms_.end()) continue;
      const auto &d = uit->second.data;
      if (d.size() < 16) continue;
      float v[4];
      std::memcpy(v, d.data(), sizeof(v));
      char buf[128];
      std::snprintf(buf, sizeof(buf), " %s=(%.3g %.3g %.3g %.3g)", name, v[0], v[1], v[2], v[3]);
      fog += buf;
    }
    if (!fog.empty()) logInfo("vk-uniforms:" + fog);
    auto stats = drawStats_;
    drawStats_ = {};
    stats.memAllocs = memoryAllocations_;
    stats.memAllocLimit = limits_.maxMemoryAllocationCount;
    return stats;
  }

  static bool drawReadsDepth(uint64_t stateFlags) {
    const uint32_t dt = static_cast<uint32_t>(
        (stateFlags & BGFX_STATE_DEPTH_TEST_MASK) >> BGFX_STATE_DEPTH_TEST_SHIFT);
    return dt >= 1u && dt <= 6u;
  }

  void analyzeFramePasses(const WyvernViewPass *views, uint32_t numViews, bool clearOnly,
                          bool windowed, int32_t lastBackbufferView, int32_t lastScene) {
    passPlans_.clear();
    depthTexEvents_.clear();

    auto recordDepthBindings = [&](const WyvernDrawCall &draw, uint32_t point, bool outside) {
      if (!draw.numBindings || !draw.bindings) return;
      for (unsigned b = 0; b < draw.numBindings; ++b) {
        const auto &bind = draw.bindings[b];
        if (bind.type != 0 && bind.type != 3) continue;
        auto tit = textures_.find(bind.handle);
        if (tit != textures_.end() && tit->second.isDepth)
          depthTexEvents_.push_back({point, bind.handle, outside, false, false});
      }
    };

    bool rpActive = false;
    uint16_t rpFbh = 0xfffeu;
    bool backbufferCleared = false;
    bool drewOverlay = false;

    auto endPass = [&]() {
      rpActive = false;
      rpFbh = 0xfffeu;
    };

    auto openOrMerge = [&](uint16_t fbh, uint8_t colorCount, VkFormat depthFmt, uint16_t depthTex,
                           const WyvernViewPass *clearView, bool fullRect) -> PassPlan & {
      const VkImageAspectFlags dsAsp = aspects(depthFmt);
      if (rpActive && rpFbh == fbh) {
        PassPlan &cur = passPlans_.back();
        if (clearView) {
          if (clearView->clearFlags & 2) {
            cur.writesDepth = true;
            if (fullRect && (dsAsp & VK_IMAGE_ASPECT_DEPTH_BIT)) cur.seenFullDepthClear = true;
            else if (!cur.seenFullDepthClear && (dsAsp & VK_IMAGE_ASPECT_DEPTH_BIT)) cur.readsDepth = true;
          }
          if (clearView->clearFlags & 4) {
            cur.writesStencil = true;
            if (fullRect && (dsAsp & VK_IMAGE_ASPECT_STENCIL_BIT)) cur.seenFullStencilClear = true;
            else if (!cur.seenFullStencilClear && (dsAsp & VK_IMAGE_ASPECT_STENCIL_BIT)) cur.readsStencil = true;
          }
        }
        return cur;
      }
      PassPlan p{};
      p.fbh = fbh;
      p.depthTex = depthTex;
      p.colorCount = colorCount;
      if (fbh == 0xffff && !backbufferCleared) {
        p.isFirstBbPass = true;
        backbufferCleared = true;
      }
      if (clearView) {
        if (fullRect && (clearView->clearFlags & 1)) {
          for (unsigned c = 0; c < colorCount && c < 8u; ++c)
            if (clearView->clearMask & (1u << c)) p.fullClearColorMask |= uint8_t(1u << c);
        }
        if (clearView->clearFlags & 2) {
          p.writesDepth = true;
          if (fullRect && (dsAsp & VK_IMAGE_ASPECT_DEPTH_BIT)) {
            p.fullClearDepth = true;
            p.seenFullDepthClear = true;
          } else if (dsAsp & VK_IMAGE_ASPECT_DEPTH_BIT) {
            p.readsDepth = true;
          }
        }
        if (clearView->clearFlags & 4) {
          p.writesStencil = true;
          if (fullRect && (dsAsp & VK_IMAGE_ASPECT_STENCIL_BIT)) {
            p.fullClearStencil = true;
            p.seenFullStencilClear = true;
          } else if (dsAsp & VK_IMAGE_ASPECT_STENCIL_BIT) {
            p.readsStencil = true;
          }
        }
      }
      passPlans_.push_back(p);
      rpActive = true;
      rpFbh = fbh;
      return passPlans_.back();
    };

    for (uint32_t i = 0; !clearOnly && i < numViews; ++i) {
      const auto &v = views[i];
      if ((v.numBlits && !v.blits) || (v.numDraws && !v.draws)) break;
      bool badBindings = false;
      for (unsigned j = 0; j < v.numDraws; ++j)
        if (v.draws[j].numBindings && !v.draws[j].bindings) {
          badBindings = true;
          break;
        }
      if (badBindings) break;
      if (v.numBlits) {
        endPass();
        const uint32_t pt = static_cast<uint32_t>(passPlans_.size());
        for (uint32_t j = 0; j < v.numBlits; ++j) {
          if (auto si = textures_.find(v.blits[j].src); si != textures_.end() && si->second.isDepth)
            depthTexEvents_.push_back({pt, v.blits[j].src, true, true, false});
          if (auto di = textures_.find(v.blits[j].dst); di != textures_.end() && di->second.isDepth)
            depthTexEvents_.push_back({pt, v.blits[j].dst, true, true, true});
        }
      }
      // Scaled world views render into the scene image with fixed load/store ops.
      if (v.fbh == 0xffff && int32_t(i) <= lastScene) {
        endPass();
        for (unsigned j = 0; j < v.numDraws; ++j)
          recordDepthBindings(v.draws[j], static_cast<uint32_t>(passPlans_.size()), true);
        continue;
      }
      unsigned first = 0;
      if (!(v.clearFlags & 7)) {
        while (first < v.numDraws && v.draws[first].compute) {
          endPass();
          recordDepthBindings(v.draws[first++], static_cast<uint32_t>(passPlans_.size()), true);
        }
        if (first == v.numDraws) continue;
      }
      VkExtent2D extent{};
      uint8_t colorCount = 0;
      VkFormat depthFmt = VK_FORMAT_UNDEFINED;
      uint16_t depthTex = 0xffffu;
      if (v.fbh == 0xffff) {
        if (!windowed) break;
        extent = logicalExtent_;
        colorCount = 1;
        depthFmt = depthFormat_;
      } else {
        auto it = offscreenFbs_.find(v.fbh);
        if (it == offscreenFbs_.end() || it->second.attachments.empty()) break;
        const auto &off = it->second;
        if (off.target.fb != VK_NULL_HANDLE) {
          extent = off.target.extent;
          colorCount = static_cast<uint8_t>(off.target.colors);
          depthFmt = off.target.depth;
          for (const auto &a : off.attachments) {
            if (auto tit = textures_.find(a.handle.idx); tit != textures_.end() && tit->second.isDepth) {
              depthTex = a.handle.idx;
              break;
            }
          }
        } else {
          unsigned sampleBits = 0;
          bool haveExt = false;
          bool missingTex = false;
          for (const auto &a : off.attachments) {
            auto tit = textures_.find(a.handle.idx);
            if (tit == textures_.end()) {
              missingTex = true;
              break;
            }
            const auto &tex = tit->second;
            if (!haveExt) {
              extent = {mipSize(tex.width, a.mip), mipSize(tex.height, a.mip)};
              haveExt = true;
            }
            if (tex.isDepth) {
              depthFmt = tex.format;
              depthTex = a.handle.idx;
              sampleBits = 0;
            } else {
              ++colorCount;
              if (!depthFmt) sampleBits = std::max(sampleBits, unsigned((tex.flags >> 12) & 7));
            }
          }
          if (missingTex) break;
          // Rebuilding an MSAA target queues InitLayout and ends any active pass before drawing.
          if (!caps_.disableMsaa && !depthFmt && sampleBits > 1 && sampleBits <= 4) endPass();
        }
      }
      const auto &r = v.rect;
      if (r[0] >= extent.width || r[1] >= extent.height) continue;
      VkRect2D rect{{r[0], r[1]}, {extent.width - r[0], extent.height - r[1]}};
      if (r[2]) rect.extent.width = std::min<unsigned>(rect.extent.width, r[2]);
      if (r[3]) rect.extent.height = std::min<unsigned>(rect.extent.height, r[3]);
      const bool fullRect = rect.offset.x == 0 && rect.offset.y == 0 &&
                            rect.extent.width == extent.width && rect.extent.height == extent.height;
      const bool needOverlayHere = (static_cast<int32_t>(i) == lastBackbufferView && caps_.fpsOverlay != nullptr);
      if ((v.clearFlags & 7) || needOverlayHere) {
        openOrMerge(v.fbh, colorCount, depthFmt, depthTex, &v, fullRect);
      }
      if (v.scissor[2] || v.scissor[3]) rect = intersect(rect, v.scissor);
      const VkImageAspectFlags dsAsp = aspects(depthFmt);
      for (uint32_t j = first; j < v.numDraws; ++j) {
        const auto &draw = v.draws[j];
        if (draw.compute) {
          endPass();
          recordDepthBindings(draw, static_cast<uint32_t>(passPlans_.size()), true);
          continue;
        }
        if (draw.program == 0xffff ||
            (draw.indirectBuffer == 0xffff &&
             (!draw.numInstances || (draw.indexBuffer != 0xffff ? !draw.numIndices :
              (!draw.numVertices || (!draw.streamMask && draw.numVertices == UINT32_MAX)))))) {
          continue;
        }
        const auto sc = draw.hasScissor ? intersect(rect, draw.scissor) : rect;
        if (!sc.extent.width || !sc.extent.height) continue;
        PassPlan &cur = openOrMerge(v.fbh, colorCount, depthFmt, depthTex, nullptr, false);
        recordDepthBindings(draw, static_cast<uint32_t>(passPlans_.size() - 1), false);
        if (dsAsp & VK_IMAGE_ASPECT_DEPTH_BIT) {
          if (!cur.seenFullDepthClear && drawReadsDepth(draw.stateFlags)) cur.readsDepth = true;
          if (draw.stateFlags & BGFX_STATE_WRITE_Z) cur.writesDepth = true;
        }
        if (dsAsp & VK_IMAGE_ASPECT_STENCIL_BIT) {
          if (draw.stencil) {
            if (!cur.seenFullStencilClear) cur.readsStencil = true;
            cur.writesStencil = true;
          }
        }
      }
      if (static_cast<int32_t>(i) == lastBackbufferView) {
        if (caps_.fpsOverlay) openOrMerge(v.fbh, colorCount, depthFmt, depthTex, nullptr, false);
        drewOverlay = true;
      }
    }
    if (windowed && !backbufferCleared) {
      openOrMerge(0xffff, 1, depthFormat_, 0xffffu, nullptr, false);
      if (!drewOverlay && caps_.fpsOverlay) drewOverlay = true;
    } else if (windowed && !drewOverlay && caps_.fpsOverlay) {
      openOrMerge(0xffff, 1, depthFormat_, 0xffffu, nullptr, false);
      drewOverlay = true;
    }

    for (size_t s = passPlans_.size(); s-- > 0;) {
      if (passPlans_[s].fbh == 0xffff) {
        passPlans_[s].isLastBbPass = true;
        break;
      }
    }

    // Track per-depth-texture validity within this frame as we compute each pass's load/store ops.
    struct DepthState {
      uint16_t tex;
      bool depthValid, stencilValid;
      bool frameClearedDepth, frameClearedStencil;
    };
    std::array<DepthState, 16> depthStates{};
    size_t numDepthStates = 0;
    auto findDepthState = [&](uint16_t tex) -> DepthState * {
      for (size_t idx = 0; idx < numDepthStates; ++idx)
        if (depthStates[idx].tex == tex) return &depthStates[idx];
      if (numDepthStates >= depthStates.size()) return nullptr;
      auto tit = textures_.find(tex);
      if (tit == textures_.end()) return nullptr;
      depthStates[numDepthStates] = {tex, tit->second.depthValid, tit->second.stencilValid, false, false};
      return &depthStates[numDepthStates++];
    };

    const VkImageAspectFlags bbDsAsp = aspects(depthFormat_);
    const bool bbHasDepth = (bbDsAsp & VK_IMAGE_ASPECT_DEPTH_BIT) != 0;
    const bool bbHasStencil = (bbDsAsp & VK_IMAGE_ASPECT_STENCIL_BIT) != 0;

    for (size_t s = 0; s < passPlans_.size(); ++s) {
      // Apply any depth-destination blits that ran right before segment s.
      for (const auto &ev : depthTexEvents_) {
        if (ev.isOutsidePass && ev.point == s && ev.isBlitDst) {
          if (auto *ds = findDepthState(ev.tex)) {
            const VkImageAspectFlags asp = aspects(textures_.at(ev.tex).format);
            if (asp & VK_IMAGE_ASPECT_DEPTH_BIT) ds->depthValid = true;
            if (asp & VK_IMAGE_ASPECT_STENCIL_BIT) ds->stencilValid = true;
          }
        }
      }

      PassPlan &p = passPlans_[s];
      if (p.fbh == 0xffff) {
        bool laterNeedsDepth = false, laterNeedsStencil = false;
        for (size_t k = s + 1; k < passPlans_.size(); ++k) {
          if (passPlans_[k].fbh != 0xffff) continue;
          if (passPlans_[k].fullClearDepth) break;
          if (passPlans_[k].readsDepth) {
            laterNeedsDepth = true;
            break;
          }
        }
        for (size_t k = s + 1; k < passPlans_.size(); ++k) {
          if (passPlans_[k].fbh != 0xffff) continue;
          if (passPlans_[k].fullClearStencil) break;
          if (passPlans_[k].readsStencil) {
            laterNeedsStencil = true;
            break;
          }
        }
        if (!bbHasDepth) {
          p.depthLoad = kLoadDontCare;
          p.depthStore = kStoreDontCare;
        } else {
          p.depthStore = laterNeedsDepth ? kStoreStore : kStoreDontCare;
          if (p.fullClearDepth) p.depthLoad = kLoadClear;
          else if (p.isFirstBbPass) p.depthLoad = (p.readsDepth || laterNeedsDepth) ? kLoadClear : kLoadDontCare;
          else p.depthLoad = (p.readsDepth || laterNeedsDepth) ? kLoadLoad : kLoadDontCare;
        }
        if (!bbHasStencil) {
          p.stencilLoad = kLoadDontCare;
          p.stencilStore = kStoreDontCare;
        } else {
          p.stencilStore = laterNeedsStencil ? kStoreStore : kStoreDontCare;
          if (p.fullClearStencil) p.stencilLoad = kLoadClear;
          else if (p.isFirstBbPass)
            p.stencilLoad = (p.readsStencil || laterNeedsStencil) ? kLoadClear : kLoadDontCare;
          else p.stencilLoad = (p.readsStencil || laterNeedsStencil) ? kLoadLoad : kLoadDontCare;
        }
        continue;
      }

      // Offscreen pass: MSAA multisample discard mask per color slot.
      for (unsigned c = 0; c < p.colorCount && c < 8u; ++c) {
        const uint8_t bit = uint8_t(1u << c);
        bool laterLoadsMs = false, laterOverwritesMs = false;
        for (size_t k = s + 1; k < passPlans_.size(); ++k) {
          if (passPlans_[k].fbh != p.fbh) continue;
          if (passPlans_[k].fullClearColorMask & bit) laterOverwritesMs = true;
          else laterLoadsMs = true;
          break;
        }
        bool frameClearedMs = false;
        for (size_t k = 0; k <= s; ++k) {
          if (passPlans_[k].fbh == p.fbh && (passPlans_[k].fullClearColorMask & bit)) {
            frameClearedMs = true;
            break;
          }
        }
        if (!laterLoadsMs && (frameClearedMs || laterOverwritesMs)) p.msDiscardMask |= bit;
      }

      // Offscreen depth/stencil liveness.
      if (p.depthTex == 0xffffu) {
        p.depthLoad = kLoadDontCare;
        p.depthStore = kStoreDontCare;
        p.stencilLoad = kLoadDontCare;
        p.stencilStore = kStoreDontCare;
        continue;
      }
      auto tit = textures_.find(p.depthTex);
      if (tit == textures_.end()) continue;
      const auto &dtex = tit->second;
      const VkImageAspectFlags dsAsp = aspects(dtex.format);
      const bool hasDepth = (dsAsp & VK_IMAGE_ASPECT_DEPTH_BIT) != 0;
      const bool hasStencil = (dsAsp & VK_IMAGE_ASPECT_STENCIL_BIT) != 0;
      const bool writeOnly = (dtex.flags & 0x8000u) != 0;
      DepthState *ds = findDepthState(p.depthTex);
      const bool curDepthValid = ds ? ds->depthValid : true;
      const bool curStencilValid = ds ? ds->stencilValid : true;
      if (ds) {
        if (p.fullClearDepth) ds->frameClearedDepth = true;
        if (p.fullClearStencil) ds->frameClearedStencil = true;
      }
      const bool frameClearedDepth = ds ? ds->frameClearedDepth : p.fullClearDepth;
      const bool frameClearedStencil = ds ? ds->frameClearedStencil : p.fullClearStencil;

      bool laterReadsDepth = false, laterOverwritesDepth = false;
      bool laterReadsStencil = false, laterOverwritesStencil = false;
      for (size_t k = s + 1; k <= passPlans_.size(); ++k) {
        for (const auto &ev : depthTexEvents_) {
          if (!ev.isOutsidePass || ev.point != k || ev.tex != p.depthTex) continue;
          if (ev.isBlit) {
            if (hasDepth && !laterOverwritesDepth) laterReadsDepth = true;
            if (hasStencil && !laterOverwritesStencil) laterReadsStencil = true;
          } else {
            if (dtex.format == VK_FORMAT_S8_UINT) {
              if (!laterOverwritesStencil) laterReadsStencil = true;
            } else if (hasDepth && !laterOverwritesDepth) {
              laterReadsDepth = true;
            }
          }
        }
        if (k == passPlans_.size()) break;
        const PassPlan &q = passPlans_[k];
        if (q.depthTex == p.depthTex) {
          if (hasDepth && !laterReadsDepth && !laterOverwritesDepth) {
            if (q.fullClearDepth) laterOverwritesDepth = true;
            else if (q.readsDepth) laterReadsDepth = true;
          }
          if (hasStencil && !laterReadsStencil && !laterOverwritesStencil) {
            if (q.fullClearStencil) laterOverwritesStencil = true;
            else if (q.readsStencil) laterReadsStencil = true;
          }
        }
        for (const auto &ev : depthTexEvents_) {
          if (ev.isOutsidePass || ev.point != k || ev.tex != p.depthTex) continue;
          if (dtex.format == VK_FORMAT_S8_UINT) {
            if (!laterOverwritesStencil) laterReadsStencil = true;
          } else if (hasDepth && !laterOverwritesDepth) {
            laterReadsDepth = true;
          }
        }
      }

      if (!hasDepth) {
        p.depthLoad = kLoadDontCare;
        p.depthStore = kStoreDontCare;
      } else {
        if (p.fullClearDepth) p.depthLoad = kLoadClear;
        else if (p.seenFullDepthClear && !p.readsDepth) p.depthLoad = kLoadDontCare;
        else if (!curDepthValid && !p.readsDepth && !laterReadsDepth) p.depthLoad = kLoadDontCare;
        else if (writeOnly && !p.readsDepth && !laterReadsDepth && (laterOverwritesDepth || frameClearedDepth))
          p.depthLoad = kLoadDontCare;
        else p.depthLoad = kLoadLoad;

        if (laterReadsDepth) p.depthStore = kStoreStore;
        else if (laterOverwritesDepth) p.depthStore = kStoreDontCare;
        else if (!curDepthValid && !p.writesDepth) p.depthStore = kStoreDontCare;
        else if (writeOnly && frameClearedDepth) p.depthStore = kStoreDontCare;
        else p.depthStore = kStoreStore;
      }

      if (!hasStencil) {
        p.stencilLoad = kLoadDontCare;
        p.stencilStore = kStoreDontCare;
      } else {
        if (p.fullClearStencil) p.stencilLoad = kLoadClear;
        else if (p.seenFullStencilClear && !p.readsStencil) p.stencilLoad = kLoadDontCare;
        else if (!curStencilValid && !p.readsStencil && !laterReadsStencil) p.stencilLoad = kLoadDontCare;
        else if (writeOnly && !p.readsStencil && !laterReadsStencil &&
                 (laterOverwritesStencil || frameClearedStencil))
          p.stencilLoad = kLoadDontCare;
        else p.stencilLoad = kLoadLoad;

        if (laterReadsStencil) p.stencilStore = kStoreStore;
        else if (laterOverwritesStencil) p.stencilStore = kStoreDontCare;
        else if (!curStencilValid && !p.writesStencil) p.stencilStore = kStoreDontCare;
        else if (writeOnly && frameClearedStencil) p.stencilStore = kStoreDontCare;
        else p.stencilStore = kStoreStore;
      }

      if (ds) {
        if (p.depthStore == kStoreStore && (p.depthLoad == kLoadClear || p.writesDepth || ds->depthValid))
          ds->depthValid = true;
        else if (p.depthStore == kStoreDontCare)
          ds->depthValid = false;
        if (p.stencilStore == kStoreStore && (p.stencilLoad == kLoadClear || p.writesStencil || ds->stencilValid))
          ds->stencilValid = true;
        else if (p.stencilStore == kStoreDontCare)
          ds->stencilValid = false;
      }
    }
    if (quirks_.sameDepthStencilLoadOp) {
      // LOAD wins over CLEAR: clears are only folded when the op stays CLEAR, else they are recorded in the pass.
      for (auto &p : passPlans_)
        if (p.depthLoad != p.stencilLoad)
          p.depthLoad = p.stencilLoad = (p.depthLoad == kLoadLoad || p.stencilLoad == kLoadLoad) ? kLoadLoad : kLoadClear;
    }
  }

  bool submitViews(const WyvernViewPass *views,
                   uint32_t numViews,
                   bool clearOnly,
                   const float fallbackClearRgba[4],
                   uint32_t *outDrawsExecuted,
                   uint32_t sceneWidth = 0, uint32_t sceneHeight = 0) {
    if (outDrawsExecuted) *outDrawsExecuted = 0;
    if (pendingPresent_ && !present()) return false;
    if (swapchain_ && !currentWindow()) return suspend();
    if (!swapchain_ && (surfaceLostActive_ || caps_.allowLateSurface)) return true;
    const bool windowed = swapchain_ != VK_NULL_HANDLE;
    if (!device_ || deviceRemoved_ || (numViews && !views)) return false;

    pollTiming();
    FrameSync &fs = frames_[frameIndex_];
    int64_t t0 = clockNs();
    VkResult vr = vk_.waitForFences(device_, 1, &fs.inFlight, VK_TRUE, UINT64_MAX);
    drawStats_.fenceNs += clockNs() - t0;
    if (vr != VK_SUCCESS) {
      deviceRemoved_ = true;
      setLastError(std::string("vkWaitForFences failed: ") + vkResultName(vr));
      return false;
    }

    completedSerial_ = std::max(completedSerial_, fs.serial);
    if (fs.descPoolEpoch != descriptorEpoch_ || fs.descPoolUsed >= kMaxDescriptorSetsPerFrame - 256) {
      if (vk_.resetDescriptorPool(device_, fs.descPool, 0) != VK_SUCCESS) return fail("descriptor pool reset failed");
      fs.descPoolEpoch = descriptorEpoch_;
      fs.descPoolUsed = 0;
      if (++fs.descCacheGen == 0) {
        for (auto &e : fs.descCache) e.gen = 0;
        for (auto &e : fs.fastDescByProg) e.gen = 0;
        fs.descCacheGen = 1;
      }
    }
    for (auto &buf : fs.retired) freeBuffer(buf);
    fs.retired.clear();
    reapRetired(completedSerial_);
    reclaimStaging(completedSerial_);
    serviceTextureDump();

    // The normal frame-reuse fence has already completed. Never add a GPU wait.
    if (fs.submitted) {
      uint64_t ticks[2]{};
      if (fs.timer && vk_.getQueryPoolResults(device_, fs.timer, 0, 2, sizeof(ticks), ticks,
                                               sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
        const double ns = ((ticks[1] - ticks[0]) & timestampMask_) * timestampPeriod_;
        if (ns > 0 && ns < 2e9) caps_.gpuTime(static_cast<int64_t>(ns), false);
      } else {
        caps_.gpuTime(clockNs() - fs.submitted, true);
        if (fs.timer) vk_.destroyQueryPool(device_, fs.timer, nullptr);
        fs.timer = VK_NULL_HANDLE;
      }
      fs.submitted = 0;
    }
    uint32_t imageIdx = 0;
    const bool scaled = sceneWidth && sceneHeight &&
                        (sceneWidth < logicalExtent_.width || sceneHeight < logicalExtent_.height);
    if (windowed && !clearOnly && numViews && (srgb_ != views[0].srgbBackbuffer || (scaled && canScale_ && !sceneBlit_))) {
      srgb_ = views[0].srgbBackbuffer;
      sceneBlit_ |= scaled;
      const SwapchainCreateResult sr = createSwapchainResources(logicalExtent_.width, logicalExtent_.height);
      if (sr == SwapchainCreateResult::SurfaceLost) return deferSurface("sRGB swapchain recreation");
      if (sr != SwapchainCreateResult::Ok) return fail("sRGB swapchain recreation failed");
    }
    if (windowed) {
      // A paused producer need not make forward progress. Let the game
      // process its suspend command instead of blocking the render thread.
      t0 = clockNs();
      vr = vk_.acquireNextImageKHR(device_, swapchain_, 100000000ULL, fs.imageAvailable, VK_NULL_HANDLE,
                                   &imageIdx);
      drawStats_.acquireNs += clockNs() - t0;
      if (vr == VK_TIMEOUT || vr == VK_NOT_READY) return true;
      if (vr == VK_ERROR_SURFACE_LOST_KHR || vr == VK_ERROR_OUT_OF_DATE_KHR)
        return deferSurface("vkAcquireNextImageKHR");
      if (vr != VK_SUCCESS && vr != VK_SUBOPTIMAL_KHR) {
        deviceRemoved_ = true;
        setLastError(std::string("vkAcquireNextImageKHR failed: ") + vkResultName(vr));
        return false;
      }
    }
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vk_.resetCommandBuffer(fs.cmd, 0) != VK_SUCCESS ||
        vk_.beginCommandBuffer(fs.cmd, &begin) != VK_SUCCESS)
      return fail("frame reset failed");
    if (fs.timer) {
      vk_.cmdResetQueryPool(fs.cmd, fs.timer, 0, 2);
      vk_.cmdWriteTimestamp(fs.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, fs.timer, 0);
    }
    fs.uboOffset = 0;
    if (++fs.frameGen == 0) {
      for (auto &kv : shaders_) kv.second.lastUboFrameGen = 0;
      fs.frameGen = 1;
    }

    // Record queued texture layout transitions, staging copies, and mip blits at the top of the frame.
    flushPendingUploads(fs.cmd, nextSerial_);

    int32_t lastBackbufferView = -1;
    if (windowed && !clearOnly) {
      for (uint32_t i = 0; i < numViews; ++i) {
        const auto &v = views[i];
        if (v.fbh != 0xffff) continue;
        if (!(v.clearFlags & 7)) {
          unsigned first = 0;
          while (first < v.numDraws && v.draws && v.draws[first].compute) ++first;
          if (first == v.numDraws) continue;
        }
        if (v.rect[0] >= logicalExtent_.width || v.rect[1] >= logicalExtent_.height) continue;
        lastBackbufferView = static_cast<int32_t>(i);
      }
    }

    // Simple/Fancy draws the world directly to the window. Include its initial
    // sky/clear and stop before the orthographic HUD. Texture FBOs stay independent.
    int32_t lastScene = -1;
    VkExtent2D sceneLogical{sceneWidth, sceneHeight}, sceneExtent = sceneLogical;
    if (isSwappedRotation(swapchainRotation_)) std::swap(sceneExtent.width, sceneExtent.height);
    if (canScale_ && sceneBlit_ && sceneWidth && sceneHeight && sceneWidth <= logicalExtent_.width &&
        sceneHeight <= logicalExtent_.height &&
        (sceneWidth < logicalExtent_.width || sceneHeight < logicalExtent_.height)) {
      for (int32_t i = 0; i <= lastBackbufferView; ++i) {
        const auto &v = views[i];
        if (v.fbh == 0xffff && v.numDraws && std::abs(v.projMat[15]) < .001f &&
            std::abs(std::abs(v.projMat[11]) - 1.f) < .001f)
          lastScene = i;
      }
    }
    if (lastScene >= 0 && !prepareScene(fs, sceneExtent)) lastScene = -1;
    if (lastScene < 0 && !sceneWidth && fs.sceneFb) releaseScene(fs);

    // Earlier frames may already have written a newly marked target.
    if (!clearOnly && markVertexSampledTargets(views, numViews)) barrierForVertexReads(fs.cmd);

    // The scene pass is only resumed if an offscreen view, blit or dispatch interrupts it.
    uint8_t sceneDsStore = kStoreDontCare;
    bool sceneStarted = false;
    for (int32_t i = 0; i <= lastScene; ++i) {
      const auto &v = views[i];
      sceneStarted |= v.fbh == 0xffff;
      if (sceneStarted && (v.fbh != 0xffff || v.numBlits ||
                           (v.draws && std::any_of(v.draws, v.draws + v.numDraws,
                                                   [](const WyvernDrawCall &d) { return d.compute; }))))
        sceneDsStore = kStoreStore;
    }

    analyzeFramePasses(views, numViews, clearOnly, windowed, lastBackbufferView, lastScene);
    size_t passPlanCursor = 0;

    // Active render-pass tracker: keeps a pass open across consecutive views targeting the same
    // framebuffer and folds full clears into the render pass loadOp.
    bool rpActive = false;
    VkFramebuffer activeFb = VK_NULL_HANDLE;
    bool sceneDrawn = false, sceneResolved = false;
    int32_t rpLastView = -1;
    OffscreenFbResource *rpOff = nullptr;
    bool backbufferCleared = false;
    bool drewOverlay = false;
    CmdStateCache cmdState{};

    struct FoldedClears {
      uint8_t colorMask = 0;
      bool depth = false;
      bool stencil = false;
    };

    auto endActivePass = [&]() {
      if (!rpActive) return;
      vk_.cmdEndRenderPass(fs.cmd);
      if (rpOff) {
        resolveMips(fs.cmd, *rpOff);
        for (const auto &a : rpOff->attachments)
          if (textures_.at(a.handle.idx).vertexSampled) {
            barrierForVertexReads(fs.cmd);
            break;
          }
      }
      rpActive = false;
      activeFb = VK_NULL_HANDLE;
      rpLastView = -1;
      rpOff = nullptr;
      cmdState.reset();
    };

    auto beginPassFor = [&](int32_t viewIdx, uint16_t fbh, const Target &target, OffscreenFbResource *off,
                            const WyvernViewPass *clearView) -> FoldedClears {
      FoldedClears folded{};
      if (rpActive && activeFb == target.fb) {
        if (viewIdx >= 0 && rpLastView != viewIdx) {
          ++drawStats_.passesMerged;
          rpLastView = viewIdx;
        }
        return folded;
      }
      endActivePass();
      const bool scene = fs.sceneFb && target.fb == fs.sceneFb;
      const PassPlan *plan = nullptr;
      if (!scene && passPlanCursor < passPlans_.size() && passPlans_[passPlanCursor].fbh == fbh) {
        plan = &passPlans_[passPlanCursor++];
      }
      VkRenderPassBeginInfo rp{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
      VkClearValue clears[18]{};
      if (scene) {
        // Sampled by the upscale blit, so it stays in COLOR_ATTACHMENT and always stores.
        const bool first = !sceneDrawn;
        const VkImageAspectFlags asp = aspects(depthFormat_);
        const uint8_t load = first ? kLoadClear : kLoadLoad;
        const uint32_t key = makeSwapchainPassKey(
            load, false, first, (asp & VK_IMAGE_ASPECT_DEPTH_BIT) ? load : kLoadDontCare, sceneDsStore,
            (asp & VK_IMAGE_ASPECT_STENCIL_BIT) ? load : kLoadDontCare, sceneDsStore);
        rp.renderPass = getOrCreateSwapchainPass(key);
        rp.framebuffer = target.fb;
        rp.renderArea.extent = target.extent;
        if (first) {
          std::copy_n(fallbackClearRgba ? fallbackClearRgba : clearColor_, 4, clears[0].color.float32);
          clears[1].depthStencil = {1.0f, 0};
          rp.clearValueCount = 2;
          rp.pClearValues = clears;
          sceneDrawn = true;
        }
        auditBegunSwapchainPass(key);
      } else if (fbh == 0xffff) {
        const VkImageAspectFlags dsAsp = aspects(depthFormat_);
        const bool isFirst = !backbufferCleared;
        const bool finalPresent = plan ? plan->isLastBbPass : true;
        const bool foldColor = plan && clearView && (plan->fullClearColorMask & 1u) != 0;
        // After an upscale the colour is already there; only depth/stencil start fresh.
        const bool clearsColor = isFirst && !sceneResolved;
        const uint8_t colorLoad = (clearsColor || foldColor) ? kLoadClear : kLoadLoad;
        const uint8_t depthLoad =
            plan ? plan->depthLoad
                 : ((dsAsp & VK_IMAGE_ASPECT_DEPTH_BIT) ? (isFirst ? kLoadClear : kLoadLoad) : kLoadDontCare);
        const uint8_t depthStore =
            plan ? plan->depthStore : ((dsAsp & VK_IMAGE_ASPECT_DEPTH_BIT) ? kStoreStore : kStoreDontCare);
        const uint8_t stencilLoad =
            plan ? plan->stencilLoad
                 : ((dsAsp & VK_IMAGE_ASPECT_STENCIL_BIT) ? (isFirst ? kLoadClear : kLoadLoad) : kLoadDontCare);
        const uint8_t stencilStore =
            plan ? plan->stencilStore : ((dsAsp & VK_IMAGE_ASPECT_STENCIL_BIT) ? kStoreStore : kStoreDontCare);
        const uint32_t key = makeSwapchainPassKey(colorLoad, finalPresent, clearsColor,
                                                  depthLoad, depthStore, stencilLoad, stencilStore);
        rp.renderPass = getOrCreateSwapchainPass(key);
        rp.framebuffer = framebuffers_[imageIdx];
        rp.renderArea.extent = swapchainExtent_;
        if (colorLoad == kLoadClear) {
          const float *c = foldColor ? ((clearView->clearFlags & 0x8000) ? clearView->palette[0] : clearView->clearColor)
                                     : (fallbackClearRgba ? fallbackClearRgba : clearColor_);
          std::copy_n(c, 4, clears[0].color.float32);
          if (foldColor) folded.colorMask = 1u;
        }
        if (depthLoad == kLoadClear) {
          if (plan && plan->fullClearDepth && clearView) {
            clears[1].depthStencil.depth = clearView->clearDepth;
            folded.depth = true;
          } else {
            clears[1].depthStencil.depth = 1.0f;
          }
        }
        if (stencilLoad == kLoadClear) {
          if (plan && plan->fullClearStencil && clearView) {
            clears[1].depthStencil.stencil = clearView->clearStencil;
            folded.stencil = true;
          } else {
            clears[1].depthStencil.stencil = 0u;
          }
        }
        if (colorLoad == kLoadClear || depthLoad == kLoadClear || stencilLoad == kLoadClear) {
          rp.clearValueCount = (depthFormat_ != VK_FORMAT_UNDEFINED && depthView_ != VK_NULL_HANDLE) ? 2u : 1u;
          rp.pClearValues = clears;
        }
        backbufferCleared = true;
        auditBegunSwapchainPass(key);
      } else {
        const VkImageAspectFlags dsAsp = aspects(target.depth);
        const uint8_t colorClearMask = (plan && clearView) ? plan->fullClearColorMask : 0u;
        const uint8_t msDiscardMask = (plan && target.samples != VK_SAMPLE_COUNT_1_BIT) ? plan->msDiscardMask : 0u;
        const uint8_t depthLoad =
            plan ? plan->depthLoad : ((dsAsp & VK_IMAGE_ASPECT_DEPTH_BIT) ? kLoadLoad : kLoadDontCare);
        const uint8_t depthStore =
            plan ? plan->depthStore : ((dsAsp & VK_IMAGE_ASPECT_DEPTH_BIT) ? kStoreStore : kStoreDontCare);
        const uint8_t stencilLoad =
            plan ? plan->stencilLoad : ((dsAsp & VK_IMAGE_ASPECT_STENCIL_BIT) ? kLoadLoad : kLoadDontCare);
        const uint8_t stencilStore =
            plan ? plan->stencilStore : ((dsAsp & VK_IMAGE_ASPECT_STENCIL_BIT) ? kStoreStore : kStoreDontCare);
        const uint32_t key = makeOffscreenPassKey(
            colorClearMask, msDiscardMask, depthLoad, depthStore, stencilLoad, stencilStore,
            deviceInfo_.compute && anyComputeCreated_);
        rp.renderPass = getOrCreateOffscreenPass(*off, key);
        rp.framebuffer = target.fb;
        rp.renderArea.extent = target.extent;
        uint32_t attIdx = 0;
        unsigned colorSlot = 0;
        bool anyClear = false;
        for (const auto &a : off->attachments) {
          auto tit = textures_.find(a.handle.idx);
          if (tit == textures_.end()) continue;
          auto &tex = tit->second;
          if (tex.isDepth) {
            if (depthLoad == kLoadClear || stencilLoad == kLoadClear) {
              clears[attIdx].depthStencil.depth =
                  (plan && plan->fullClearDepth && clearView) ? clearView->clearDepth : 1.0f;
              clears[attIdx].depthStencil.stencil =
                  (plan && plan->fullClearStencil && clearView) ? clearView->clearStencil : 0u;
              anyClear = true;
              if (depthLoad == kLoadClear && plan && plan->fullClearDepth && clearView) folded.depth = true;
              if (stencilLoad == kLoadClear && plan && plan->fullClearStencil && clearView) folded.stencil = true;
            }
            if (dsAsp & VK_IMAGE_ASPECT_DEPTH_BIT) {
              if (depthStore == kStoreDontCare) tex.depthValid = false;
              else if (depthLoad == kLoadClear || (plan && plan->writesDepth)) tex.depthValid = true;
            }
            if (dsAsp & VK_IMAGE_ASPECT_STENCIL_BIT) {
              if (stencilStore == kStoreDontCare) tex.stencilValid = false;
              else if (stencilLoad == kLoadClear || (plan && plan->writesStencil)) tex.stencilValid = true;
            }
            ++attIdx;
          } else {
            if (target.samples != VK_SAMPLE_COUNT_1_BIT) ++attIdx;  // skip resolve slot
            if (colorSlot < 8u && (colorClearMask & (1u << colorSlot)) && clearView) {
              const float *c =
                  (clearView->clearFlags & 0x8000) ? clearView->palette[colorSlot] : clearView->clearColor;
              std::copy_n(c, 4, clears[attIdx].color.float32);
              anyClear = true;
              folded.colorMask |= uint8_t(1u << colorSlot);
            }
            ++attIdx;
            ++colorSlot;
          }
        }
        if (anyClear) {
          rp.clearValueCount = attIdx;
          rp.pClearValues = clears;
        }
        auditBegunOffscreenPass(target, key);
      }
      vk_.cmdBeginRenderPass(fs.cmd, &rp, VK_SUBPASS_CONTENTS_INLINE);
      ++drawStats_.renderPasses;
      rpActive = true;
      activeFb = target.fb;
      rpLastView = viewIdx;
      rpOff = off;
      cmdState.reset();
      return folded;
    };

    auto ensureViewport = [&](const VkViewport &vp) {
      if (!cmdState.viewportSet ||
          cmdState.viewport.x != vp.x || cmdState.viewport.y != vp.y ||
          cmdState.viewport.width != vp.width || cmdState.viewport.height != vp.height ||
          cmdState.viewport.minDepth != vp.minDepth || cmdState.viewport.maxDepth != vp.maxDepth) {
        vk_.cmdSetViewport(fs.cmd, 0, 1, &vp);
        cmdState.viewport = vp;
        cmdState.viewportSet = true;
      } else {
        ++drawStats_.bindSkips;
      }
    };

    auto resolveScene = [&] {
      if (!sceneDrawn || sceneResolved) return;
      endActivePass();
      VkImage dst = swapchainImages_[imageIdx];
      transitionImageRaw(fs.cmd, fs.sceneColor.image, swapchainFormat_, 1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                         VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, 0, 1);
      // Source stage TRANSFER chains this transition behind the acquire semaphore wait.
      VkImageMemoryBarrier acquired{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
      acquired.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      acquired.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
      acquired.srcQueueFamilyIndex = acquired.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      acquired.image = dst;
      acquired.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      vk_.cmdPipelineBarrier(fs.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
                             0, nullptr, 1, &acquired);
      VkImageBlit blit{};
      blit.srcSubresource = blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      blit.srcOffsets[1] = {int32_t(sceneExtent.width), int32_t(sceneExtent.height), 1};
      blit.dstOffsets[1] = {int32_t(swapchainExtent_.width), int32_t(swapchainExtent_.height), 1};
      vk_.cmdBlitImage(fs.cmd, fs.sceneColor.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
      transitionImageRaw(fs.cmd, dst, swapchainFormat_, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                         VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, 0, 1);
      sceneResolved = true;
    };

    uint32_t executed = 0;
    for (uint32_t i = 0; !clearOnly && i < numViews; ++i) {
      ++currentViewSeq_;
      const auto &v = views[i];
      if ((v.numBlits && !v.blits) || (v.numDraws && !v.draws) ||
          std::any_of(v.draws, v.draws + v.numDraws,
                      [](const WyvernDrawCall &d) { return d.numBindings && !d.bindings; })) {
        reject("missing frame data");
        continue;
      }
      if (v.numBlits) {
        endActivePass();
        for (uint32_t j = 0; j < v.numBlits; ++j)
          if (!recordBlit(fs.cmd, v.blits[j])) reject("invalid texture blit");
      }
      ViewMatCache vmc{};
      vmc.init(v);
      // Compute-only views need no framebuffer, including in headless mode.
      unsigned first = 0;
      if (!(v.clearFlags & 7)) {
        while (first < v.numDraws && v.draws[first].compute) {
          endActivePass();
          const auto &draw = v.draws[first++];
          if (draw.applyUniforms) draw.applyUniforms(this, draw);
          if (failedPrograms_.count(draw.program)) {
            ++drawStats_.pipeline;
            ++drawStats_.rejected;
            continue;
          }
          if (!dispatch(fs, v, vmc, draw)) reject("compute dispatch failed");
          if (deviceRemoved_) return false;
        }
        if (first == v.numDraws) continue;
      }
      Target target{};
      OffscreenFbResource *off = nullptr;
      const bool scene = v.fbh == 0xffff && int32_t(i) <= lastScene;
      if (v.fbh == 0xffff && !scene && sceneDrawn && !sceneResolved) resolveScene();
      if (scene) {
        target = {resumePass_, fs.sceneFb, sceneExtent, depthFormat_, 1, VK_SAMPLE_COUNT_1_BIT,
                  false, sceneLogical, swapchainRotation_};
      } else if (v.fbh == 0xffff) {
        if (!windowed) return fail("no backbuffer");
        target = {resumePass_, framebuffers_[imageIdx], swapchainExtent_, depthFormat_, 1,
                  VK_SAMPLE_COUNT_1_BIT, false, logicalExtent_, swapchainRotation_};
      } else {
        auto it = offscreenFbs_.find(v.fbh);
        if (it == offscreenFbs_.end() || !prepareTarget(it->second)) {
          if (deviceRemoved_) return false;
          reject("invalid framebuffer");
          continue;
        }
        // Rebuilding a multisampled target queues layout transitions this frame's pass depends on.
        if (!pendingImageOps_.empty()) {
          endActivePass();
          flushPendingUploads(fs.cmd, nextSerial_);
        }
        off = &it->second;
        off->lastUse = nextSerial_;
        for (const auto &a : off->attachments) {
          if (auto tit = textures_.find(a.handle.idx); tit != textures_.end()) tit->second.lastUse = nextSerial_;
        }
        target = off->target;
        target.bottomLeft = caps_.bottomLeftRenderTargets;
        target.logicalExtent = target.extent;
        target.rotation = SurfaceRotation::Identity;
      }
      auto rasterCoords = [&](const uint16_t input[4]) {
        std::array<uint16_t, 4> result;
        std::copy_n(input, 4, result.begin());
        if (scene)
          adapter::scaleBackbufferRect(result.data(), logicalExtent_.width, logicalExtent_.height,
                                       sceneWidth, sceneHeight);
        return result;
      };
      const auto r = rasterCoords(v.rect);
      if (r[0] >= target.logicalExtent.width || r[1] >= target.logicalExtent.height) {
        for (unsigned j = first; j < v.numDraws; ++j)
          if (!v.draws[j].compute) ++drawStats_.clipped;
        continue;
      }
      VkRect2D rect{{r[0], r[1]}, {target.logicalExtent.width - r[0], target.logicalExtent.height - r[1]}};
      if (r[2]) rect.extent.width = std::min<unsigned>(rect.extent.width, r[2]);
      if (r[3]) rect.extent.height = std::min<unsigned>(rect.extent.height, r[3]);
      // Only clip the scissor and clear to the target. Shrinking the viewport
      // here would squeeze a partially visible quad into the remaining pixels.
      const auto width = r[2] ? r[2] : rect.extent.width;
      const auto height = r[3] ? r[3] : rect.extent.height;
      // Offscreen GL targets mirror Y (bottom-left); backbuffer pre-rotates with negative height so GL winding holds.
      const VkViewport viewport = buildViewport(float(r[0]), float(r[1]), float(width), float(height),
                                                target.logicalExtent, target.rotation, target.bottomLeft);
      auto rasterRect = [&](VkRect2D box) {
        if (target.bottomLeft) {
          box.offset.y = int32_t(target.extent.height - box.extent.height) - box.offset.y;
          return box;
        }
        return rotateRect(box, target.logicalExtent, target.rotation);
      };

      const bool needOverlayHere = (static_cast<int32_t>(i) == lastBackbufferView && caps_.fpsOverlay != nullptr);

      // Open pass immediately only when view has clears or must draw the overlay.
      // Otherwise open lazily on the first non-empty, unclipped draw.
      if ((v.clearFlags & 7) || needOverlayHere) {
        const auto folded = beginPassFor(static_cast<int32_t>(i), v.fbh, target, off, &v);
        VkClearRect area{rasterRect(rect), 0, 1};
        VkClearAttachment clear{};
        if (v.clearFlags & 1) {
          clear.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
          std::copy_n(v.clearColor, 4, clear.clearValue.color.float32);
          for (unsigned c = 0; c < target.colors; ++c) {
            if (!(v.clearMask & (1u << c)) || (c < 8u && (folded.colorMask & (1u << c)))) continue;
            if (v.clearFlags & 0x8000) std::copy_n(v.palette[c], 4, clear.clearValue.color.float32);
            clear.colorAttachment = c;
            vk_.cmdClearAttachments(fs.cmd, 1, &clear, 1, &area);
          }
        }
        const uint16_t remDsFlags = static_cast<uint16_t>((v.clearFlags & 6) &
            ~(folded.depth ? 2u : 0u) & ~(folded.stencil ? 4u : 0u));
        clear.aspectMask = aspects(target.depth) & remDsFlags;
        if (clear.aspectMask) {
          clear.clearValue.depthStencil = {v.clearDepth, v.clearStencil};
          vk_.cmdClearAttachments(fs.cmd, 1, &clear, 1, &area);
        }
      }

      if (v.scissor[2] || v.scissor[3]) rect = intersect(rect, rasterCoords(v.scissor).data());
      for (uint32_t j = first; j < v.numDraws; ++j) {
        const auto &draw = v.draws[j];
        if (draw.applyUniforms) draw.applyUniforms(this, draw);
        if (draw.compute) {
          endActivePass();
          if (failedPrograms_.count(draw.program)) {
            ++drawStats_.pipeline;
            ++drawStats_.rejected;
            continue;
          }
          if (!dispatch(fs, v, vmc, draw)) reject("compute dispatch failed");
          if (deviceRemoved_) return false;
          continue;
        }
        // Keep view clears and uniform replay even for empty draws. Indirect
        // commands supply their own counts. GL passes +0x54 verbatim.
        if (draw.program == 0xffff ||
            (draw.indirectBuffer == 0xffff &&
             (!draw.numInstances || (draw.indexBuffer != 0xffff ? !draw.numIndices :
              (!draw.numVertices || (!draw.streamMask && draw.numVertices == UINT32_MAX)))))) {
          ++drawStats_.empty;
          continue;
        }
        const auto sc = draw.hasScissor ? intersect(rect, rasterCoords(draw.scissor).data()) : rect;
        if (!sc.extent.width || !sc.extent.height) {
          ++drawStats_.clipped;
          continue;
        }
        beginPassFor(static_cast<int32_t>(i), v.fbh, target, off, nullptr);
        ensureViewport(viewport);
        activeTarget_ = off;
        if (recordDrawCall(fs, v, vmc, draw, rasterRect(sc), target, cmdState)) ++executed;
        else ++drawStats_.rejected;
        activeTarget_ = nullptr;
        if (deviceRemoved_) return false;
      }
      if (!scene && static_cast<int32_t>(i) == lastBackbufferView) {
        if (caps_.fpsOverlay) {
          beginPassFor(static_cast<int32_t>(i), v.fbh, target, off, nullptr);
          recordFpsOverlay(fs.cmd);
        }
        drewOverlay = true;
      }
    }
    resolveScene();
    if (windowed && !backbufferCleared) {
      Target bbTarget{resumePass_, framebuffers_[imageIdx], swapchainExtent_, depthFormat_, 1,
                      VK_SAMPLE_COUNT_1_BIT, false, logicalExtent_, swapchainRotation_};
      beginPassFor(-1, 0xffff, bbTarget, nullptr, nullptr);
      if (!drewOverlay && caps_.fpsOverlay) {
        recordFpsOverlay(fs.cmd);
        drewOverlay = true;
      }
    } else if (windowed && !drewOverlay && caps_.fpsOverlay) {
      Target bbTarget{resumePass_, framebuffers_[imageIdx], swapchainExtent_, depthFormat_, 1,
                      VK_SAMPLE_COUNT_1_BIT, false, logicalExtent_, swapchainRotation_};
      beginPassFor(-1, 0xffff, bbTarget, nullptr, nullptr);
      recordFpsOverlay(fs.cmd);
      drewOverlay = true;
    }
    endActivePass();
    if (fs.timer) vk_.cmdWriteTimestamp(fs.cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, fs.timer, 1);
    if (vk_.endCommandBuffer(fs.cmd) != VK_SUCCESS || vk_.resetFences(device_, 1, &fs.inFlight) != VK_SUCCESS)
      return fail("frame recording failed");

    VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    if (sceneResolved) waitStage |= VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.waitSemaphoreCount = windowed;
    si.pWaitSemaphores = &fs.imageAvailable;
    si.pWaitDstStageMask = &waitStage;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &fs.cmd;
    si.signalSemaphoreCount = windowed;
    si.pSignalSemaphores = windowed ? &renderFinished_[imageIdx] : nullptr;

    if (caps_.gpuTime) fs.submitted = clockNs();
    vr = vk_.queueSubmit(graphicsQueue_, 1, &si, fs.inFlight);
    if (vr != VK_SUCCESS) {
      deviceRemoved_ = true;
      setLastError(std::string("vkQueueSubmit failed: ") + vkResultName(vr));
      return false;
    }

    fs.serial = nextSerial_++;
    pendingPresent_ = windowed;
    pendingImageIndex_ = imageIdx;
    if (windowed) {
      lastSwapchainImage_ = imageIdx;
      lastSwapchainImageValid_ = true;
    }
    frameIndex_ = (frameIndex_ + 1) % kMaxFramesInFlight;
    if (outDrawsExecuted) *outDrawsExecuted = executed;
    return true;
  }

  bool readSwapchain(void *outRgba, uint32_t maxBytes, uint32_t *outWidth, uint32_t *outHeight, bool unrotate) {
    if (!device_ || deviceRemoved_ || !swapchain_ || !swapchainTransferSrc_ || !lastSwapchainImageValid_ ||
        lastSwapchainImage_ >= swapchainImages_.size()) {
      return false;
    }
    const bool rgba = (swapchainFormat_ == VK_FORMAT_R8G8B8A8_UNORM || swapchainFormat_ == VK_FORMAT_R8G8B8A8_SRGB);
    const bool bgra = (swapchainFormat_ == VK_FORMAT_B8G8R8A8_UNORM || swapchainFormat_ == VK_FORMAT_B8G8R8A8_SRGB);
    if (!rgba && !bgra) return false;
    const uint32_t pw = swapchainExtent_.width;
    const uint32_t ph = swapchainExtent_.height;
    const uint32_t lw = logicalExtent_.width;
    const uint32_t lh = logicalExtent_.height;
    const uint32_t ow = unrotate ? lw : pw;
    const uint32_t oh = unrotate ? lh : ph;
    if (outWidth) *outWidth = ow;
    if (outHeight) *outHeight = oh;
    const VkDeviceSize bytes = VkDeviceSize(pw) * ph * 4;
    if (!outRgba || !pw || !ph || !ow || !oh || maxBytes < VkDeviceSize(ow) * oh * 4) return false;
    if (vk_.deviceWaitIdle(device_) != VK_SUCCESS) return false;

    BufferResource staging{};
    if (!createHostVisibleBuffer(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 0, false, nullptr, staging)) return false;
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {pw, ph, 1};
    const VkImage img = swapchainImages_[lastSwapchainImage_];
    bool ok = runOneShotCommand([&](VkCommandBuffer cmd) {
      VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
      b.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
      b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
      b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      b.image = img;
      b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      b.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT;
      b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
      vk_.cmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &b);
      vk_.cmdCopyImageToBuffer(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, staging.buffer, 1, &region);
      b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
      b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
      b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
      b.dstAccessMask = 0;
      vk_.cmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &b);
    });
    if (ok) {
      {
        const uint8_t *src = staging.mapped;
        auto *dst = static_cast<uint8_t *>(outRgba);
        auto copyPx = [&](uint8_t *d, const uint8_t *s) {
          d[0] = bgra ? s[2] : s[0];
          d[1] = s[1];
          d[2] = bgra ? s[0] : s[2];
          d[3] = s[3];
        };
        if (!unrotate || swapchainRotation_ == SurfaceRotation::Identity) {
          for (uint32_t i = 0; i < pw * ph; ++i) copyPx(dst + i * 4, src + i * 4);
        } else {
          for (uint32_t y = 0; y < lh; ++y) {
            for (uint32_t x = 0; x < lw; ++x) {
              uint32_t xp = x, yp = y;
              if (swapchainRotation_ == SurfaceRotation::Rotate90) {
                xp = lh - 1 - y;
                yp = x;
              } else if (swapchainRotation_ == SurfaceRotation::Rotate180) {
                xp = lw - 1 - x;
                yp = lh - 1 - y;
              } else if (swapchainRotation_ == SurfaceRotation::Rotate270) {
                xp = y;
                yp = lw - 1 - x;
              }
              copyPx(dst + (y * lw + x) * 4, src + (yp * pw + xp) * 4);
            }
          }
        }
      }
    }
    vk_.destroyBuffer(device_, staging.buffer, nullptr);
    freeSlice(staging.memory);
    return ok;
  }

  bool present(bool *presented = nullptr) {
    if (presented) *presented = false;
    if (!device_ || deviceRemoved_) return false;
    if (!pendingPresent_) return true;
    if (!currentWindow()) return suspend();
    pendingPresent_ = false;
    VkPresentInfoKHR pi{};
    pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &renderFinished_[pendingImageIndex_];
    pi.swapchainCount = 1;
    pi.pSwapchains = &swapchain_;
    pi.pImageIndices = &pendingImageIndex_;

    const int64_t t0 = clockNs();
    const VkResult vr = vk_.queuePresentKHR(presentQueue_, &pi);
    drawStats_.presentNs += clockNs() - t0;
    pollTiming();
    if (vr == VK_ERROR_OUT_OF_DATE_KHR || vr == VK_ERROR_SURFACE_LOST_KHR)
      return deferSurface("vkQueuePresentKHR");
    if (vr == VK_SUCCESS || vr == VK_SUBOPTIMAL_KHR) {
      if (presented) *presented = true;
      surfaceLostAttempts_ = 0;
      maybeSavePipelineCacheAsync();
      // When falling back to IDENTITY (unsupported non-pure transform), Android reports
      // SUBOPTIMAL on every present. Recreate only if the surface transform or extent changed.
      VkSurfaceCapabilitiesKHR now{};
      if (vr == VK_SUBOPTIMAL_KHR &&
          querySurfaceCapabilities(now) == VK_SUCCESS &&
          now.currentTransform == createdSurfaceTransform_ && now.currentExtent.width == createdSurfaceExtent_.width &&
          now.currentExtent.height == createdSurfaceExtent_.height)
        return true;
      if (vr == VK_SUBOPTIMAL_KHR) {
        const auto sr = createSwapchainResources(0, 0);
        if (sr == SwapchainCreateResult::SurfaceLost) return deferSurface("suboptimal surface");
        return sr == SwapchainCreateResult::Ok;
      }
      return true;
    }
    if (vr == VK_ERROR_DEVICE_LOST) deviceRemoved_ = true;
    setLastError(std::string("vkQueuePresentKHR failed: ") + vkResultName(vr));
    return false;
  }

  // Losing the Android surface is normal and can last arbitrarily long.
  // Retry only at a subsequent submit, never from a flip or a resume notification.
  bool deferSurface(const char *where) {
    detachSurface();
    if (++surfaceLostAttempts_ == 1) {
      savePipelineCacheToDisk();  // surface loss is the usual signal that the app was backgrounded
      logInfo(std::string(where) + ": waiting for the game window " + surfaceLostDetail_);
    }
    surfaceLostActive_ = true;
    surfaceLostNextRetry_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(330);
    return true;
  }

  bool hasShader(bgfx::ShaderHandle h) const {
    auto it = shaders_.find(h.idx);
    return it != shaders_.end() && it->second.module != VK_NULL_HANDLE;
  }

  bool hasProgram(bgfx::ProgramHandle h) const {
    auto it = programs_.find(h.idx);
    return it != programs_.end() && it->second.valid;
  }

  bool hasBuffer(bgfx::Handle h) const {
    if (h.type == bgfx::Handle::IndexBuffer) {
      auto it = indexBuffers_.find(h.idx);
      return it != indexBuffers_.end() && it->second.buffer != VK_NULL_HANDLE;
    }
    if (h.type == bgfx::Handle::VertexBuffer) {
      auto it = vertexBuffers_.find(h.idx);
      return it != vertexBuffers_.end() && it->second.buffer != VK_NULL_HANDLE;
    }
    return false;
  }

  bool recreateSwapchain(ANativeWindow *newWindow, uint32_t width, uint32_t height) {
    if (device_ == VK_NULL_HANDLE || !surfaceExtsEnabled_ || !swapchainExtEnabled_) {
      setLastError("recreateSwapchain called without a surface/swapchain-capable VkDevice");
      return false;
    }
    auto *candidate = newWindow ? newWindow : window_;
    if (caps_.readNativeWindow) {
      auto *published = caps_.readNativeWindow(caps_.windowProviderContext);
      if (!published || published != candidate) return suspend();
    }
    if (!candidate) return false;
    if (candidate == window_ && surfaceLostActive_ &&
        std::chrono::steady_clock::now() < surfaceLostNextRetry_) return true;

    if (candidate != window_ || !surface_) {
      if (surface_) {
        detachSurface();
        // The surface owner may change while waiting for the GPU to drain.
        if (caps_.readNativeWindow && caps_.readNativeWindow(caps_.windowProviderContext) != candidate)
          return true;
      }
      if (!attachSurface(candidate)) return deferSurface("recreateSwapchain");
    }
    const auto sr = createSwapchainResources(width, height, true);
    if (sr == SwapchainCreateResult::SurfaceLost) return deferSurface("recreateSwapchain");
    if (sr != SwapchainCreateResult::Ok) return false;
    if (surfaceLostActive_ && caps_.onSurfaceRecovered)
      caps_.onSurfaceRecovered(caps_.windowProviderContext, surfaceLostAttempts_);
    surfaceLostActive_ = false;
    surfaceLostDetail_.clear();
    return true;
  }

  bool clearAndPresent(float r, float g, float b, float a) {
    if (!swapchain_ || deviceRemoved_) return false;
    if (pendingPresent_) return present();
    float color[] = {r, g, b, a};
    return submitViews(nullptr, 0, true, color, nullptr) && present();
  }

  // ---- Upstream bgfx::RendererContextI implementation ----

  bgfx::RendererType::Enum getRendererType() const override { return bgfx::RendererType::Vulkan; }
  const char *getRendererName() const override { return "Vulkan"; }
  bool isDeviceRemoved() override { return deviceRemoved_; }

  void flip() override {
    if (swapchain_ != VK_NULL_HANDLE && !deviceRemoved_) {
      clearAndPresent(clearColor_[0], clearColor_[1], clearColor_[2], clearColor_[3]);
    }
  }

  void createIndexBuffer(bgfx::IndexBufferHandle _handle, const bgfx::Memory *_mem, uint16_t _flags) override {
    if (!bgfx::isValid(_handle) || !_mem || !_mem->data || _mem->size == 0) return;
    destroyBufferEntry(indexBuffers_, _handle.idx);
    BufferResource buf{};
    if (createHostVisibleBuffer(_mem->size, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, _flags, false, _mem->data, buf)) {
      indexBuffers_[_handle.idx] = buf;
    }
  }

  void destroyIndexBuffer(bgfx::IndexBufferHandle _handle) override {
    if (!bgfx::isValid(_handle)) return;
    destroyBufferEntry(indexBuffers_, _handle.idx);
  }

  void createVertexLayout(bgfx::VertexLayoutHandle _handle, const bgfx::VertexLayout &_layout) override {
    if (!bgfx::isValid(_handle)) return;
    vertexLayouts_.insert_or_assign(_handle.idx, _layout);
  }

  void destroyVertexLayout(bgfx::VertexLayoutHandle _handle) override {
    if (!bgfx::isValid(_handle)) return;
    vertexLayouts_.erase(_handle.idx);
    rdVertexLayouts_.erase(_handle.idx);
  }

  void createVertexBuffer(bgfx::VertexBufferHandle _handle, const bgfx::Memory *_mem,
                          bgfx::VertexLayoutHandle _layoutHandle, uint16_t _flags) override {
    if (!bgfx::isValid(_handle) || !_mem || !_mem->data || _mem->size == 0) return;
    destroyBufferEntry(vertexBuffers_, _handle.idx);
    BufferResource buf{};
    if (createHostVisibleBuffer(_mem->size, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, _flags, false, _mem->data, buf)) {
      buf.layoutHandle = _layoutHandle.idx;
      vertexBuffers_[_handle.idx] = buf;
    }
  }

  void destroyVertexBuffer(bgfx::VertexBufferHandle _handle) override {
    if (!bgfx::isValid(_handle)) return;
    destroyBufferEntry(vertexBuffers_, _handle.idx);
  }

  void createDynamicIndexBuffer(bgfx::IndexBufferHandle _handle, uint32_t _size, uint16_t _flags) override {
    if (!bgfx::isValid(_handle) || _size == 0) return;
    destroyBufferEntry(indexBuffers_, _handle.idx);
    BufferResource buf{};
    if (createHostVisibleBuffer(_size, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, _flags, true, nullptr, buf)) {
      indexBuffers_[_handle.idx] = buf;
    }
  }

  void updateDynamicIndexBuffer(bgfx::IndexBufferHandle _handle,
                                uint32_t _offset,
                                uint32_t _size,
                                const bgfx::Memory *_mem) override {
    if (!bgfx::isValid(_handle) || !_mem || !_mem->data) return;
    auto it = indexBuffers_.find(_handle.idx);
    if (it == indexBuffers_.end()) return;
    const uint32_t copyBytes = std::min<uint32_t>(_size, _mem->size);
    if (copyBytes && !uploadToBuffer(it->second, _offset, copyBytes, _mem->data))
      reject("dynamic buffer update failed");
  }

  void destroyDynamicIndexBuffer(bgfx::IndexBufferHandle _handle) override { destroyIndexBuffer(_handle); }

  void createDynamicVertexBuffer(bgfx::VertexBufferHandle _handle, uint32_t _size, uint16_t _flags) override {
    if (!bgfx::isValid(_handle) || _size == 0) return;
    destroyBufferEntry(vertexBuffers_, _handle.idx);
    BufferResource buf{};
    if (createHostVisibleBuffer(_size, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, _flags, true, nullptr, buf)) {
      vertexBuffers_[_handle.idx] = buf;
    }
  }

  void updateDynamicVertexBuffer(bgfx::VertexBufferHandle _handle,
                                 uint32_t _offset,
                                 uint32_t _size,
                                 const bgfx::Memory *_mem) override {
    if (!bgfx::isValid(_handle) || !_mem || !_mem->data) return;
    auto it = vertexBuffers_.find(_handle.idx);
    if (it == vertexBuffers_.end()) return;
    const uint32_t copyBytes = std::min<uint32_t>(_size, _mem->size);
    if (copyBytes && !uploadToBuffer(it->second, _offset, copyBytes, _mem->data))
      reject("dynamic buffer update failed");
  }

  void destroyDynamicVertexBuffer(bgfx::VertexBufferHandle _handle) override { destroyVertexBuffer(_handle); }

  void logShaderFailureOnce(uint64_t hash, uint16_t handle, const std::string &why) {
    char prefix[96];
    std::snprintf(prefix, sizeof(prefix), "shader skipped (handle=%u hash=%016llx): ",
                  handle, static_cast<unsigned long long>(hash));
    const std::string msg = prefix + why;
    gLastError = msg;
    if (!shaderErrorLogged_.insert(hash).second) return;
#if defined(__ANDROID__)
    status::setError(msg.c_str());
    __android_log_print(ANDROID_LOG_ERROR, "WyvernVK", "%s", msg.c_str());
#else
    std::fprintf(stderr, "[WyvernVK ERROR] %s\n", msg.c_str());
#endif
  }

  void logProgramFailureOnce(uint64_t key, uint16_t handle, uint16_t vsh, uint16_t fsh, const std::string &why) {
    char prefix[96];
    std::snprintf(prefix, sizeof(prefix), "program skipped (prog=%u vs=%u fs=%u): ",
                  handle, vsh, fsh);
    const std::string msg = prefix + why;
    gLastError = msg;
    if (!programErrorLogged_.insert(key).second) return;
#if defined(__ANDROID__)
    status::setError(msg.c_str());
    __android_log_print(ANDROID_LOG_ERROR, "WyvernVK", "%s", msg.c_str());
#else
    std::fprintf(stderr, "[WyvernVK ERROR] %s\n", msg.c_str());
#endif
  }

  void createShader(bgfx::ShaderHandle _handle, const bgfx::Memory *_mem) override {
    if (!bgfx::isValid(_handle) || !_mem || !_mem->data || _mem->size == 0) {
      setLastError("createShader called with invalid handle or empty memory");
      return;
    }
    destroyShader(_handle);

    const uint64_t rawHash = hashBytes64(_mem->data, _mem->size);
    CompiledShader compiled{};
    std::string err;
    if (!compileBgfxShaderBlob(_mem->data, _mem->size, shaderCache_.isEnabled() ? &shaderCache_ : nullptr, compiled, err)) {
      failedShaders_.insert(_handle.idx);
      logShaderFailureOnce(rawHash, _handle.idx, "createShader failed: " + err);
      return;
    }

    ShaderResource sr{};
    if (!reflectBindings(compiled, sr.bindings, sr.inputs)) {
      failedShaders_.insert(_handle.idx);
      logShaderFailureOnce(compiled.blobHash, _handle.idx, "unsupported SPIR-V descriptor declaration");
      return;
    }
    sr.translated = !compiled.wasPrecompiledSpirv;
    parseUniformBlock(compiled.spirv, sr.ublock);
    if (sr.translated && compiled.stage != ShaderStage::Compute &&
        !readVaryings(compiled.spirv, compiled.stage, sr.varyings)) {
      failedShaders_.insert(_handle.idx);
      logShaderFailureOnce(compiled.blobHash, _handle.idx, "invalid shader varying declaration");
      return;
    }
    sr.usesFragCoord = compiled.usesFragCoord;
    sr.usesDerivatives = compiled.usesDerivatives;
    VkShaderModuleCreateInfo smci{};
    smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smci.codeSize = compiled.spirv.size() * sizeof(uint32_t);
    smci.pCode = compiled.spirv.data();

    VkShaderModule mod = VK_NULL_HANDLE;
    const VkResult vr = vk_.createShaderModule(device_, &smci, nullptr, &mod);
    if (vr != VK_SUCCESS) {
      failedShaders_.insert(_handle.idx);
      logShaderFailureOnce(compiled.blobHash, _handle.idx,
                           std::string("vkCreateShaderModule failed: ") + vkResultName(vr));
      return;
    }

    if (compiled.stage == ShaderStage::Vertex && (!sr.varyings.empty() || !sr.inputs.empty()))
      sr.vertexWords = std::move(compiled.spirv);
    sr.module = mod;
    sr.stage = compiled.stage;
    sr.blobHash = compiled.blobHash;
    sr.uniformBinding = compiled.uniformBinding;
    sr.uniformBufferSize = compiled.uniformBufferSize;
    sr.uniforms = std::move(compiled.uniforms);
    sr.attrIds = std::move(compiled.attrIds);
    sr.fromCache = compiled.fromCache;
    if (compiled.stage == ShaderStage::Vertex) {
      for (const auto &b : sr.bindings) {
        if (b.layout.descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER ||
            b.layout.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ||
            b.layout.descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) {
          anyVshSamplesTexture_ = true;
          break;
        }
      }
    } else if (compiled.stage == ShaderStage::Compute) {
      anyComputeCreated_ = true;
    }
    initShaderUniformMetadata(sr);
    shaders_[_handle.idx] = std::move(sr);
  }

  void destroyShader(bgfx::ShaderHandle _handle) override {
    if (!bgfx::isValid(_handle)) return;
    failedShaders_.erase(_handle.idx);
    auto it = shaders_.find(_handle.idx);
    if (it != shaders_.end()) {
      if (it->second.module != VK_NULL_HANDLE && device_ != VK_NULL_HANDLE) {
        const uint64_t serial = std::min(it->second.lastUse, nextSerial_ - 1);
        if (serial > completedSerial_) {
          RetiredItem item{};
          item.serial = serial;
          item.shaderModule = it->second.module;
          retiredItems_.push_back(item);
          ++drawStats_.deferredDestroys;
        } else {
          vk_.destroyShaderModule(device_, it->second.module, nullptr);
        }
      }
      shaders_.erase(it);
    }
  }

  void createProgram(bgfx::ProgramHandle _handle, bgfx::ShaderHandle _vsh, bgfx::ShaderHandle _fsh) override {
    if (!bgfx::isValid(_handle) || deviceRemoved_) return;
    destroyProgram(_handle);
    const bool hasVsh = bgfx::isValid(_vsh) && hasShader(_vsh);
    const bool hasFsh = !bgfx::isValid(_fsh) || hasShader(_fsh);
    if (!hasVsh || !hasFsh) {
      failedPrograms_.insert(_handle.idx);
      const uint64_t key = (1ull << 63) | (static_cast<uint64_t>(_vsh.idx) << 16) | _fsh.idx;
      logProgramFailureOnce(key, _handle.idx, _vsh.idx, _fsh.idx, "createProgram missing compiled shader");
      return;
    }
    ProgramResource p{};
    p.vsh = _vsh;
    p.fsh = _fsh;
    auto &first = shaders_.at(_vsh.idx);
    const bool compute = first.stage == ShaderStage::Compute;
    const uint64_t progKey =
        (first.blobHash * 1099511628211ull) ^
        (bgfx::isValid(_fsh) ? shaders_.at(_fsh.idx).blobHash : 0x9e3779b97f4a7c15ull);
    if (compute ? (!deviceInfo_.compute || bgfx::isValid(_fsh))
                : (first.stage != ShaderStage::Vertex || !bgfx::isValid(_fsh) ||
                   shaders_.at(_fsh.idx).stage != ShaderStage::Fragment)) {
      failedPrograms_.insert(_handle.idx);
      logProgramFailureOnce(progKey, _handle.idx, _vsh.idx, _fsh.idx, "invalid shader stages or queue");
      return;
    }
    p.bindings = first.bindings;
    if (!compute) {
      auto &frag = shaders_.at(_fsh.idx);
      p.bindings.insert(p.bindings.end(), frag.bindings.begin(), frag.bindings.end());
      if (first.translated && frag.translated) {
        std::vector<uint32_t> patched;
        std::string error;
        if (!linkVaryings(first.varyings, frag.varyings, first.vertexWords, patched, error)) {
          failedPrograms_.insert(_handle.idx);
          logProgramFailureOnce(progKey, _handle.idx, _vsh.idx, _fsh.idx, error);
          return;
        }
        if (!patched.empty()) {
          VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
          info.codeSize = patched.size() * sizeof(uint32_t);
          info.pCode = patched.data();
          if (vk_.createShaderModule(device_, &info, nullptr, &p.linkedVertex) != VK_SUCCESS) {
            releaseProgram(p);
            failedPrograms_.insert(_handle.idx);
            logProgramFailureOnce(progKey, _handle.idx, _vsh.idx, _fsh.idx,
                                  "linked vertex module creation failed");
            return;
          }
        }
      }
    }
    p.hasNonUboBindings = false;
    for (auto &b : p.bindings) {
      if (b.layout.descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) {
        b.layout.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
      } else {
        p.hasNonUboBindings = true;
      }
    }
    for (const auto &b : p.bindings)
      if ((b.layout.stageFlags & VK_SHADER_STAGE_VERTEX_BIT) &&
          (b.layout.descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER ||
           b.layout.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ||
           b.layout.descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE))
        p.vertexSamples = true;
    std::sort(p.bindings.begin(), p.bindings.end(),
              [](const Descriptor &a, const Descriptor &b) { return a.layout.binding < b.layout.binding; });
    std::vector<VkDescriptorSetLayoutBinding> bindings;
    bindings.reserve(p.bindings.size());
    for (auto &b : p.bindings)
      bindings.push_back(b.layout);
    VkDescriptorSetLayoutCreateInfo set{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    set.bindingCount = bindings.size();
    set.pBindings = bindings.data();
    VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layout.setLayoutCount = 1;
    layout.pSetLayouts = &p.set;
    if (vk_.createDescriptorSetLayout(device_, &set, nullptr, &p.set) != VK_SUCCESS ||
        vk_.createPipelineLayout(device_, &layout, nullptr, &p.layout) != VK_SUCCESS) {
      releaseProgram(p);
      failedPrograms_.insert(_handle.idx);
      logProgramFailureOnce(progKey, _handle.idx, _vsh.idx, _fsh.idx, "program layout creation failed");
      return;
    }
    if (compute) {
      VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
      ci.layout = p.layout;
      ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
      ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
      ci.stage.module = first.module;
      ci.stage.pName = "main";
      if (vk_.createComputePipelines(device_, pipelineCache_, 1, &ci, nullptr, &p.compute) != VK_SUCCESS) {
        releaseProgram(p);
        failedPrograms_.insert(_handle.idx);
        logProgramFailureOnce(progKey, _handle.idx, _vsh.idx, _fsh.idx, "compute pipeline creation failed");
        return;
      }
    }
    p.samplerUniformHandles.assign(p.bindings.size(), 0xffffu);
    p.samplerResolveVersion = 0;
    p.valid = true;
    programs_[_handle.idx] = std::move(p);
  }

  void releaseProgram(ProgramResource &p) {
    if (p.linkedVertex) vk_.destroyShaderModule(device_, p.linkedVertex, nullptr);
    if (p.compute) vk_.destroyPipeline(device_, p.compute, nullptr);
    if (p.layout) vk_.destroyPipelineLayout(device_, p.layout, nullptr);
    if (p.set) vk_.destroyDescriptorSetLayout(device_, p.set, nullptr);
  }

  void destroyProgram(bgfx::ProgramHandle handle) override {
    failedPrograms_.erase(handle.idx);
    pipelineLogged_.erase(handle.idx);
    auto it = programs_.find(handle.idx);
    if (it == programs_.end()) return;
    ++descriptorEpoch_;
    const uint64_t serial = std::min(it->second.lastUse, nextSerial_ - 1);
    const bool defer = serial > completedSerial_;
    lastPipeValid_ = false;
    if (size_t(handle.idx) * 2 + 1 < fastPipeByProgram_.size()) {
      fastPipeByProgram_[size_t(handle.idx) * 2].valid = false;
      fastPipeByProgram_[size_t(handle.idx) * 2 + 1].valid = false;
    }
    for (auto pipe = pipelines_.begin(); pipe != pipelines_.end();) {
      if (pipe->first.program != handle.idx) {
        ++pipe;
        continue;
      }
      if (pipe->second) {
        if (defer) {
          RetiredItem item{};
          item.serial = serial;
          item.pipeline = pipe->second;
          retiredItems_.push_back(item);
        } else {
          vk_.destroyPipeline(device_, pipe->second, nullptr);
        }
      }
      pipe = pipelines_.erase(pipe);
    }
    if (defer) {
      RetiredItem item{};
      item.serial = serial;
      item.shaderModule = it->second.linkedVertex;
      item.pipeline = it->second.compute;
      item.pipeLayout = it->second.layout;
      item.descLayout = it->second.set;
      retiredItems_.push_back(item);
      ++drawStats_.deferredDestroys;
    } else {
      releaseProgram(it->second);
    }
    programs_.erase(it);
  }

  static bool solidMagenta(const TextureResource &t, const uint8_t *data, size_t bytes) {
    // 66/67 = BGRA8/RGBA8; magenta reads the same in both. Real textures leave on the first texel.
    if ((t.bgfxFormat != 66 && t.bgfxFormat != 67) || bytes < 4) return false;
    for (size_t i = 0; i + 4 <= bytes; i += 4)
      if (data[i] != 255 || data[i + 1] != 0 || data[i + 2] != 255 || data[i + 3] != 255) return false;
    return true;
  }

  // RenderDragon TEX containers and offscreen framebuffers.
  void *createTexture(bgfx::TextureHandle _handle, const bgfx::Memory *_mem, uint64_t _flags,
                      uint8_t _skip) override {
    if (!bgfx::isValid(_handle) || device_ == VK_NULL_HANDLE || deviceRemoved_) return nullptr;
    destroyTexture(_handle);

    uint32_t magic = 0, bgfxFmt = 0;
    if (_mem && _mem->data && _mem->size >= 28) std::memcpy(&magic, _mem->data, 4);
    if (magic != kTexChunkMagic) {
      reject("expected TEX container");
      return nullptr;
    }
    std::memcpy(&bgfxFmt, _mem->data + 4, 4);
    if (bgfxFmt >= std::size(formats) || !formats[bgfxFmt].bytes) {
      reject("unknown texture ID");
      return nullptr;
    }
    uint32_t width, height, depth, numLayers, numMips;
    const uint8_t *pixelData = nullptr;
    uint32_t pixelSize = 0;

    {
      uint16_t w = 1, h = 1, d = 1, layers = 1;
      std::memcpy(&w, _mem->data + 8, 2);
      std::memcpy(&h, _mem->data + 10, 2);
      std::memcpy(&d, _mem->data + 12, 2);
      std::memcpy(&layers, _mem->data + 14, 2);
      numMips = std::max<uint32_t>(1u, _mem->data[16]);
      width = std::max<uint32_t>(1u, w);
      height = std::max<uint32_t>(1u, h);
      depth = std::max<uint32_t>(1u, d);
      numLayers = std::max<uint32_t>(1u, layers);
      const bgfx::Memory *innerMem = nullptr;
      std::memcpy(&innerMem, _mem->data + 20, sizeof(innerMem));
      if (innerMem && innerMem->data && innerMem->size > 0) {
        pixelData = innerMem->data;
        pixelSize = innerMem->size;
      }
    }

    TextureResource tex{};
    const bool srgb = (_flags & 0x200000u) && formats[bgfxFmt].srgb;
    tex.bgfxFormat = bgfxFmt;
    tex.features = formatBits_[bgfxFmt][srgb];
    tex.format = srgb ? formats[bgfxFmt].srgb : formats[bgfxFmt].linear;
    tex.bytesPerPixel = formats[bgfxFmt].bytes;
    tex.isDepth = bgfxFmt >= 85;
    tex.cube = _mem->data[17] != 0;
    tex.flags = _flags;
    if (tex.isDepth && !(tex.features & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) {
      tex.format = chooseDepthFormat();
      if (bgfxFmt == 87 && !(aspects(tex.format) & VK_IMAGE_ASPECT_STENCIL_BIT))
        tex.format = VK_FORMAT_D32_SFLOAT_S8_UINT;
      VkFormatProperties props{};
      if (tex.format) vk_.getPhysicalDeviceFormatProperties(physicalDevice_, tex.format, &props);
      tex.features = props.optimalTilingFeatures;
    }
    if (!tex.features && (bgfxFmt == 35 || bgfxFmt == 61 || (bgfxFmt < 34 && caps_.decodeRgba))) {
      tex.decode = true;
      tex.format = srgb ? formats[67].srgb : formats[67].linear;
      tex.features = formatBits_[67][srgb];
      tex.bytesPerPixel = 4;
    }
    if (!(tex.features & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) || numMips > 16) {
      reject("texture format or mip count unsupported");
      return nullptr;
    }
    const unsigned skip = std::min<unsigned>(_skip, numMips - 1);
    tex.width = mipSize(width, skip);
    tex.height = mipSize(height, skip);
    tex.depth = mipSize(depth, skip);
    tex.numMips = numMips - skip;
    tex.numLayers = numLayers * (tex.cube ? 6 : 1);
    if (!createTextureImage(tex, nullptr, 0)) {
      reject("texture allocation failed");
      return nullptr;
    }
    textures_[_handle.idx] = tex;
    if (pixelData) {
      size_t offset = 0;
      for (unsigned layer = 0; layer < tex.numLayers; ++layer) {
        for (unsigned m = 0; m < numMips; ++m) {
          unsigned w = mipSize(width, m), h = mipSize(height, m), d = mipSize(depth, m);
          size_t bytes = formats[bgfxFmt].size(w, h) * d;
          if (bytes > pixelSize - offset ||
              (m >= skip && !upload(textures_[_handle.idx], pixelData + offset, bytes, m - skip, layer, 0, 0, 0, w, h, d, 0, false))) {
            destroyTexture(_handle);
            reject("invalid texture data or failed mip upload");
            return nullptr;
          }
          offset += bytes;
        }
      }
    }
    auto &made = textures_[_handle.idx];
    if (pixelData) made.placeholder = solidMagenta(made, pixelData, pixelSize);
    fillMissingMips(made, 0, made.depth > 1 ? 1 : made.numLayers);
    return nullptr;
  }

  void updateTextureBegin(bgfx::TextureHandle /*_handle*/, uint8_t /*_side*/, uint8_t /*_mip*/) override {}

  void updateTexture(bgfx::TextureHandle handle, uint8_t side, uint8_t mip, const bgfx::Rect &r, uint16_t z,
                     uint16_t depth, uint16_t pitch, const bgfx::Memory *mem) override {
    auto it = textures_.find(handle.idx);
    if (it == textures_.end() || !mem || !mem->data || deviceRemoved_) return;
    auto &t = it->second;
    unsigned layer = t.cube ? z * 6u + side : t.depth > 1 ? 0u : z;
    if (side >= (t.cube ? 6 : 1) ||
        !upload(t, mem->data, mem->size, mip, layer, r.m_x, r.m_y, t.depth > 1 ? z : 0, r.m_width, r.m_height,
                std::max<unsigned>(1, depth), pitch))
      reject("invalid texture update");
    else if (!mip)
      t.placeholder = r.m_width == t.width && r.m_height == t.height && solidMagenta(t, mem->data, mem->size);
  }

  void updateTextureEnd() override {}
  // Unrecoverable: the adapter ends the Vulkan session and the game falls back to OpenGL.
  bool fail(const char *why) {
    setLastError(why);
    deviceRemoved_ = true;
    return false;
  }

  // GL ignores or tolerates a bad resource, draw or copy, so one of them must never take the renderer
  // down: skip it and log each reason once.
  std::set<std::string> rejectsLogged_;
  bool reject(const char *why) {
    if (rejectsLogged_.size() < 64 && rejectsLogged_.insert(why).second)
      setLastError(std::string("skipped: ") + why);
    return false;
  }

  // Every stage/access that can touch a texture while it rests in shader-read layout.
  static constexpr VkPipelineStageFlags kImageUserStages =
      VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT |
      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
      VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
  static constexpr VkAccessFlags kImageUserWrites =
      VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
      VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
  static constexpr VkAccessFlags kImageUserAccess =
      kImageUserWrites | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT |
      VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;

  // Stage/access scope a layout is used in. Transfer and compute (GENERAL) layouts are only used by
  // their own stage, so barriers into/out of them do not serialise the whole GPU.
  static void layoutScope(VkImageLayout l, bool asSource, VkPipelineStageFlags &stages, VkAccessFlags &access) {
    switch (l) {
      case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
        stages = VK_PIPELINE_STAGE_TRANSFER_BIT;
        access = VK_ACCESS_TRANSFER_WRITE_BIT;
        return;
      case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
        stages = VK_PIPELINE_STAGE_TRANSFER_BIT;
        access = asSource ? 0u : VK_ACCESS_TRANSFER_READ_BIT;
        return;
      case VK_IMAGE_LAYOUT_GENERAL:
        stages = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        access = asSource ? VK_ACCESS_SHADER_WRITE_BIT : (VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        return;
      default:  // shader-read rest layout, UNDEFINED, attachment layouts
        stages = kImageUserStages;
        access = asSource ? kImageUserWrites : kImageUserAccess;
        return;
    }
  }

  // All texture subresources rest in shader-read layout between operations.
  void transition(VkCommandBuffer cmd, const TextureResource &t, VkImageLayout from, VkImageLayout to,
                  unsigned mip = 0, unsigned count = VK_REMAINING_MIP_LEVELS) {
    transitionImageRaw(cmd, t.image, t.format, t.numLayers, from, to, mip, count);
  }

  static constexpr uint8_t kLoadLoad = 0, kLoadClear = 1, kLoadDontCare = 2;
  static constexpr uint8_t kStoreStore = 0, kStoreDontCare = 1;

  static VkAttachmentLoadOp decodeLoadOp(uint8_t v) {
    return v == kLoadClear ? VK_ATTACHMENT_LOAD_OP_CLEAR
         : v == kLoadDontCare ? VK_ATTACHMENT_LOAD_OP_DONT_CARE
                              : VK_ATTACHMENT_LOAD_OP_LOAD;
  }

  static VkAttachmentStoreOp decodeStoreOp(uint8_t v) {
    return v == kStoreDontCare ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE;
  }

  static uint32_t makeSwapchainPassKey(uint8_t colorLoad, bool finalPresent, bool isFirstBbPass,
                                       uint8_t depthLoad, uint8_t depthStore,
                                       uint8_t stencilLoad, uint8_t stencilStore) {
    return (uint32_t(colorLoad & 3u)) |
           (uint32_t(finalPresent ? 1u : 0u) << 2) |
           (uint32_t(isFirstBbPass ? 1u : 0u) << 3) |
           (uint32_t(depthLoad & 3u) << 4) |
           (uint32_t(depthStore & 1u) << 6) |
           (uint32_t(stencilLoad & 3u) << 7) |
           (uint32_t(stencilStore & 1u) << 9);
  }

  static uint32_t makeOffscreenPassKey(uint8_t colorClearMask, uint8_t msDiscardMask,
                                       uint8_t depthLoad, uint8_t depthStore,
                                       uint8_t stencilLoad, uint8_t stencilStore,
                                       bool hasCompute) {
    return uint32_t(colorClearMask) |
           (uint32_t(msDiscardMask) << 8) |
           (uint32_t(depthLoad & 3u) << 16) |
           (uint32_t(depthStore & 1u) << 18) |
           (uint32_t(stencilLoad & 3u) << 19) |
           (uint32_t(stencilStore & 1u) << 21) |
           (uint32_t(hasCompute ? 1u : 0u) << 23);
  }

  // Attachment writes -> vertex-shader reads. FRAGMENT and TRANSFER chain to the pass's own end dependency.
  void barrierForVertexReads(VkCommandBuffer cmd) {
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vk_.cmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                    VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
                                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_VERTEX_SHADER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
#ifndef __ANDROID__
    ++renderPassAudit.vertexBarriers;
#endif
  }

  // Sticky: marks render targets that a vertex shader samples. True when one is newly marked.
  bool markVertexSampledTargets(const WyvernViewPass *views, uint32_t numViews) {
    bool added = false;
    for (uint32_t i = 0; anyVshSamplesTexture_ && i < numViews; ++i) {
      for (uint32_t j = 0; views[i].draws && j < views[i].numDraws; ++j) {
        const auto &draw = views[i].draws[j];
        if (draw.compute || !draw.bindings) continue;
        auto prog = programs_.find(draw.program);
        if (prog == programs_.end() || !prog->second.vertexSamples) continue;
        for (unsigned b = 0; b < draw.numBindings; ++b) {
          const auto &bind = draw.bindings[b];
          if (bind.type != 0 && bind.type != 3) continue;
          auto tit = textures_.find(bind.handle);
          if (tit != textures_.end() && tit->second.attachment && !tit->second.vertexSampled)
            added = tit->second.vertexSampled = true;
        }
      }
    }
    return added;
  }

  static std::array<VkSubpassDependency, 2> swapchainPassDependencies(
      bool hasDepth, bool isFirstBbPass, bool loadsColor, bool storesDepthOrStencil, bool finalPresent) {
    const VkPipelineStageFlags dsStages =
        VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    const VkPipelineStageFlags passStages =
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | (hasDepth ? dsStages : 0u);

    VkSubpassDependency in{};
    in.srcSubpass = VK_SUBPASS_EXTERNAL;
    in.dstSubpass = 0;
    in.srcStageMask = passStages;
    in.dstStageMask = passStages;
    in.srcAccessMask = (!isFirstBbPass ? VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT : 0u) |
                       (hasDepth ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT : 0u);
    in.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                       (loadsColor ? VK_ACCESS_COLOR_ATTACHMENT_READ_BIT : 0u) |
                       (hasDepth ? (VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                    VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT)
                                 : 0u);

    VkSubpassDependency out{};
    out.srcSubpass = 0;
    out.dstSubpass = VK_SUBPASS_EXTERNAL;
    if (finalPresent) {
      out.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
      out.dstStageMask = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
      out.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
      out.dstAccessMask = 0;
    } else {
      out.srcStageMask = passStages;
      out.dstStageMask = passStages;
      out.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                          (storesDepthOrStencil ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT : 0u);
      out.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                          (hasDepth ? (VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                       VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT)
                                    : 0u);
    }
    return {in, out};
  }

  static std::array<VkSubpassDependency, 2> offscreenPassDependencies(
      bool hasColor, bool hasDepth, bool loadsColor, bool storesDepthOrStencil,
      bool hasCompute) {
    const VkPipelineStageFlags dsStages =
        VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    const VkPipelineStageFlags passStages =
        (hasColor ? VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT : 0u) |
        (hasDepth ? dsStages : 0u);
    const VkPipelineStageFlags shaderStages =
        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
        (hasCompute ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT : 0u);

    VkSubpassDependency in{};
    in.srcSubpass = VK_SUBPASS_EXTERNAL;
    in.dstSubpass = 0;
    // Vertex stage as a source only: a pass must not overwrite what earlier vertex work still reads.
    // The opposite direction is an explicit barrier (barrierForVertexReads), so later vertex work does not wait.
    in.srcStageMask = passStages | shaderStages | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
    in.dstStageMask = passStages;
    in.srcAccessMask = (hasColor ? VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT : 0u) |
                       (hasDepth ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT : 0u) |
                       VK_ACCESS_TRANSFER_WRITE_BIT |
                       (hasCompute ? VK_ACCESS_SHADER_WRITE_BIT : 0u);
    in.dstAccessMask = (hasColor ? (VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                    (loadsColor ? VK_ACCESS_COLOR_ATTACHMENT_READ_BIT : 0u))
                                 : 0u) |
                       (hasDepth ? (VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                    VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT)
                                 : 0u);

    VkSubpassDependency out{};
    out.srcSubpass = 0;
    out.dstSubpass = VK_SUBPASS_EXTERNAL;
    out.srcStageMask = passStages;
    out.dstStageMask = shaderStages | VK_PIPELINE_STAGE_TRANSFER_BIT;
    out.srcAccessMask = (hasColor ? VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT : 0u) |
                        ((hasDepth && storesDepthOrStencil) ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT : 0u);
    out.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT |
                        (hasCompute ? VK_ACCESS_SHADER_WRITE_BIT : 0u);
    return {in, out};
  }

  static void auditCreatedPass(const std::array<VkSubpassDependency, 2> &deps) {
#ifndef __ANDROID__
    ++renderPassAudit.created;
    for (const auto &d : deps) {
      const VkPipelineStageFlags both = d.srcStageMask | d.dstStageMask;
      if (both & VK_PIPELINE_STAGE_ALL_COMMANDS_BIT) ++renderPassAudit.allCommandsDeps;
      if (both & VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT) ++renderPassAudit.computeDeps;
      if (d.dstStageMask & VK_PIPELINE_STAGE_VERTEX_SHADER_BIT) ++renderPassAudit.vertexDeps;
      if (d.dstSubpass == VK_SUBPASS_EXTERNAL &&
          d.dstStageMask == VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT && d.dstAccessMask == 0)
        ++renderPassAudit.finalPresentBottomOfPipe;
    }
#else
    (void)deps;
#endif
  }

  void auditBegunSwapchainPass(uint32_t key) const {
#ifndef __ANDROID__
    ++renderPassAudit.begun;
    const uint8_t colorLoad = key & 3u;
    if (colorLoad == kLoadClear) ++renderPassAudit.colorLoadClear;
    else ++renderPassAudit.colorLoadLoad;
    if (depthFormat_ != VK_FORMAT_UNDEFINED && depthView_ != VK_NULL_HANDLE) {
      const VkImageAspectFlags asp = aspects(depthFormat_);
      if (asp & VK_IMAGE_ASPECT_DEPTH_BIT) {
        const uint8_t dl = (key >> 4) & 3u, ds = (key >> 6) & 1u;
        if (dl == kLoadClear) ++renderPassAudit.depthLoadClear;
        else if (dl == kLoadDontCare) ++renderPassAudit.depthLoadDontCare;
        else ++renderPassAudit.depthLoadLoad;
        if (ds == kStoreDontCare) ++renderPassAudit.depthStoreDontCare;
        else ++renderPassAudit.depthStoreStore;
      }
      if (asp & VK_IMAGE_ASPECT_STENCIL_BIT) {
        const uint8_t sl = (key >> 7) & 3u, ss = (key >> 9) & 1u;
        if (sl == kLoadClear) ++renderPassAudit.stencilLoadClear;
        else if (sl == kLoadDontCare) ++renderPassAudit.stencilLoadDontCare;
        else ++renderPassAudit.stencilLoadLoad;
        if (ss == kStoreDontCare) ++renderPassAudit.stencilStoreDontCare;
        else ++renderPassAudit.stencilStoreStore;
      }
    }
#else
    (void)key;
#endif
  }

  void auditBegunOffscreenPass(const Target &t, uint32_t key) const {
#ifndef __ANDROID__
    ++renderPassAudit.begun;
    const uint8_t colorClearMask = key & 0xffu;
    const uint8_t msDiscardMask = (key >> 8) & 0xffu;
    for (unsigned c = 0; c < t.colors; ++c) {
      if (colorClearMask & (1u << c)) ++renderPassAudit.colorLoadClear;
      else ++renderPassAudit.colorLoadLoad;
      if (t.samples != VK_SAMPLE_COUNT_1_BIT) {
        ++renderPassAudit.resolveLoadDontCare;
        if (msDiscardMask & (1u << c)) ++renderPassAudit.msStoreDontCare;
        else ++renderPassAudit.msStoreStore;
      }
    }
    if (t.depth != VK_FORMAT_UNDEFINED) {
      const VkImageAspectFlags asp = aspects(t.depth);
      if (asp & VK_IMAGE_ASPECT_DEPTH_BIT) {
        const uint8_t dl = (key >> 16) & 3u, ds = (key >> 18) & 1u;
        if (dl == kLoadClear) ++renderPassAudit.depthLoadClear;
        else if (dl == kLoadDontCare) ++renderPassAudit.depthLoadDontCare;
        else ++renderPassAudit.depthLoadLoad;
        if (ds == kStoreDontCare) ++renderPassAudit.depthStoreDontCare;
        else ++renderPassAudit.depthStoreStore;
      }
      if (asp & VK_IMAGE_ASPECT_STENCIL_BIT) {
        const uint8_t sl = (key >> 19) & 3u, ss = (key >> 21) & 1u;
        if (sl == kLoadClear) ++renderPassAudit.stencilLoadClear;
        else if (sl == kLoadDontCare) ++renderPassAudit.stencilLoadDontCare;
        else ++renderPassAudit.stencilLoadLoad;
        if (ss == kStoreDontCare) ++renderPassAudit.stencilStoreDontCare;
        else ++renderPassAudit.stencilStoreStore;
      }
    }
#else
    (void)t;
    (void)key;
#endif
  }

  void releaseTarget(OffscreenFbResource &off, bool immediate = false) {
    auto &t = off.target;
    const uint64_t serial = std::min(off.lastUse, nextSerial_ - 1);
    const bool defer = !immediate && serial > completedSerial_;
    if (immediate && device_ != VK_NULL_HANDLE) vk_.deviceWaitIdle(device_);
    if (t.pass) {
      lastPipeValid_ = false;
      for (auto &slot : fastPipeByProgram_) {
        if (slot.valid && slot.key.renderPass == t.pass) slot.valid = false;
      }
      for (auto it = pipelines_.begin(); it != pipelines_.end();) {
        if (it->first.renderPass != t.pass) {
          ++it;
          continue;
        }
        if (it->second) {
          if (defer) {
            RetiredItem item{};
            item.serial = serial;
            item.pipeline = it->second;
            retiredItems_.push_back(item);
          } else {
            vk_.destroyPipeline(device_, it->second, nullptr);
          }
        }
        it = pipelines_.erase(it);
      }
    }
    if (defer) {
      if (t.fb || t.pass) {
        RetiredItem item{};
        item.serial = serial;
        item.fb = t.fb;
        item.pass = t.pass;
        retiredItems_.push_back(item);
      }
      for (const auto &kv : off.passVariants) {
        if (kv.second && kv.second != t.pass) {
          RetiredItem item{};
          item.serial = serial;
          item.pass = kv.second;
          retiredItems_.push_back(item);
        }
      }
      for (auto view : off.views) {
        if (view) {
          RetiredItem item{};
          item.serial = serial;
          item.view = view;
          retiredItems_.push_back(item);
        }
      }
      for (auto &tex : off.multisample) {
        cancelPendingImageOps(tex.image);
        if (tex.view || tex.image || tex.memory) {
          RetiredItem item{};
          item.serial = serial;
          item.view = tex.view;
          item.image = tex.image;
          item.memory = tex.memory;
          retiredItems_.push_back(item);
        }
      }
      ++drawStats_.deferredDestroys;
    } else {
      if (t.fb) vk_.destroyFramebuffer(device_, t.fb, nullptr);
      for (const auto &kv : off.passVariants)
        if (kv.second && kv.second != t.pass) vk_.destroyRenderPass(device_, kv.second, nullptr);
      if (t.pass) vk_.destroyRenderPass(device_, t.pass, nullptr);
      for (auto view : off.views)
        vk_.destroyImageView(device_, view, nullptr);
      for (auto &tex : off.multisample) {
        cancelPendingImageOps(tex.image);
        if (tex.view) vk_.destroyImageView(device_, tex.view, nullptr);
        if (tex.image) vk_.destroyImage(device_, tex.image, nullptr);
        if (tex.memory) freeSlice(tex.memory);
      }
    }
    off.passVariants.clear();
    off.views.clear();
    off.multisample.clear();
    t = {};
  }

  bool createSwapchainRenderPass(uint32_t key, VkRenderPass &out) {
    const uint8_t colorLoad = key & 3u;
    const bool finalPresent = ((key >> 2) & 1u) != 0;
    const bool isFirstBbPass = ((key >> 3) & 1u) != 0;
    const uint8_t rawDepthLoad = (key >> 4) & 3u;
    const uint8_t rawDepthStore = (key >> 6) & 1u;
    const uint8_t rawStencilLoad = (key >> 7) & 3u;
    const uint8_t rawStencilStore = (key >> 9) & 1u;

    std::array<VkAttachmentDescription, 2> attachments{};
    attachments[0].format = swapchainFormat_;
    attachments[0].samples = VK_SAMPLE_COUNT_1_BIT;
    attachments[0].loadOp = decodeLoadOp(colorLoad);
    attachments[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachments[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachments[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachments[0].initialLayout =
        colorLoad == kLoadLoad ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
    attachments[0].finalLayout =
        finalPresent ? VK_IMAGE_LAYOUT_PRESENT_SRC_KHR : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkAttachmentReference colorRef{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference depthRef{1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};

    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &colorRef;

    const bool hasDepth = depthFormat_ != VK_FORMAT_UNDEFINED && depthView_ != VK_NULL_HANDLE;
    uint32_t attCount = 1;
    bool storesDepthOrStencil = false;
    if (hasDepth) {
      const VkImageAspectFlags asp = aspects(depthFormat_);
      const uint8_t dLoad = (asp & VK_IMAGE_ASPECT_DEPTH_BIT) ? rawDepthLoad : kLoadDontCare;
      const uint8_t dStore = (asp & VK_IMAGE_ASPECT_DEPTH_BIT) ? rawDepthStore : kStoreDontCare;
      const uint8_t sLoad = (asp & VK_IMAGE_ASPECT_STENCIL_BIT) ? rawStencilLoad : kLoadDontCare;
      const uint8_t sStore = (asp & VK_IMAGE_ASPECT_STENCIL_BIT) ? rawStencilStore : kStoreDontCare;
      const bool loadsDs = (dLoad == kLoadLoad) || (sLoad == kLoadLoad);
      storesDepthOrStencil = (dStore == kStoreStore) || (sStore == kStoreStore);
      attachments[1].format = depthFormat_;
      attachments[1].samples = VK_SAMPLE_COUNT_1_BIT;
      attachments[1].loadOp = decodeLoadOp(dLoad);
      attachments[1].storeOp = decodeStoreOp(dStore);
      attachments[1].stencilLoadOp = decodeLoadOp(sLoad);
      attachments[1].stencilStoreOp = decodeStoreOp(sStore);
      attachments[1].initialLayout =
          loadsDs ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
      attachments[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
      subpass.pDepthStencilAttachment = &depthRef;
      attCount = 2;
    }

    auto deps = swapchainPassDependencies(hasDepth, isFirstBbPass, colorLoad == kLoadLoad,
                                          storesDepthOrStencil, finalPresent);
    VkRenderPassCreateInfo rpci{};
    rpci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rpci.attachmentCount = attCount;
    rpci.pAttachments = attachments.data();
    rpci.subpassCount = 1;
    rpci.pSubpasses = &subpass;
    rpci.dependencyCount = deps.size();
    rpci.pDependencies = deps.data();

    const VkResult vr = vk_.createRenderPass(device_, &rpci, nullptr, &out);
    if (vr != VK_SUCCESS) {
      setLastError(std::string("vkCreateRenderPass failed: ") + vkResultName(vr));
      return false;
    }
    auditCreatedPass(deps);
    return true;
  }

  VkRenderPass getOrCreateSwapchainPass(uint32_t key) {
    auto it = swapchainPassVariants_.find(key);
    if (it != swapchainPassVariants_.end()) return it->second;
    VkRenderPass pass = VK_NULL_HANDLE;
    if (!createSwapchainRenderPass(key, pass)) return resumePass_;
    swapchainPassVariants_[key] = pass;
    return pass;
  }

  bool createOffscreenRenderPass(const OffscreenFbResource &off, uint32_t key, VkRenderPass &out) {
    const Target &t = off.target;
    std::vector<VkAttachmentDescription> desc;
    std::vector<VkAttachmentReference> colors;
    std::vector<VkAttachmentReference> resolves;
    VkAttachmentReference depth{};
    const uint8_t colorClearMask = key & 0xffu;
    const uint8_t msDiscardMask = (key >> 8) & 0xffu;
    const uint8_t rawDepthLoad = (key >> 16) & 3u;
    const uint8_t rawDepthStore = (key >> 18) & 1u;
    const uint8_t rawStencilLoad = (key >> 19) & 3u;
    const uint8_t rawStencilStore = (key >> 21) & 1u;
    const bool hasCompute = ((key >> 23) & 1u) != 0;
    bool loadsAnyColor = false;
    bool storesDepthOrStencil = false;

    unsigned colorSlot = 0;
    for (const auto &a : off.attachments) {
      auto it = textures_.find(a.handle.idx);
      if (it == textures_.end()) return false;
      const auto &tex = it->second;
      uint32_t idx = desc.size();
      if (tex.isDepth) {
        depth = {idx, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
        const VkImageAspectFlags asp = aspects(tex.format);
        const uint8_t dLoad = (asp & VK_IMAGE_ASPECT_DEPTH_BIT) ? rawDepthLoad : kLoadDontCare;
        const uint8_t dStore = (asp & VK_IMAGE_ASPECT_DEPTH_BIT) ? rawDepthStore : kStoreDontCare;
        const uint8_t sLoad = (asp & VK_IMAGE_ASPECT_STENCIL_BIT) ? rawStencilLoad : kLoadDontCare;
        const uint8_t sStore = (asp & VK_IMAGE_ASPECT_STENCIL_BIT) ? rawStencilStore : kStoreDontCare;
        const bool loadsDs = (dLoad == kLoadLoad) || (sLoad == kLoadLoad);
        storesDepthOrStencil = (dStore == kStoreStore) || (sStore == kStoreStore);
        desc.push_back({0, tex.format, VK_SAMPLE_COUNT_1_BIT,
                        decodeLoadOp(dLoad), decodeStoreOp(dStore),
                        decodeLoadOp(sLoad), decodeStoreOp(sStore),
                        loadsDs ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL});
      } else {
        const bool clearColor = (colorClearMask & (1u << colorSlot)) != 0;
        if (!clearColor) loadsAnyColor = true;
        if (t.samples != VK_SAMPLE_COUNT_1_BIT) {
          // 1x resolve target is completely overwritten by subpass resolve across full extent.
          resolves.push_back({idx, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL});
          desc.push_back({0, tex.format, VK_SAMPLE_COUNT_1_BIT,
                          VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_STORE,
                          VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
                          VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL});
          ++idx;
          colors.push_back({idx, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL});
          const bool discardMs = (msDiscardMask & (1u << colorSlot)) != 0;
          desc.push_back({0, tex.format, t.samples,
                          clearColor ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD,
                          discardMs ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE,
                          VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
                          clearColor ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                          VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL});
        } else {
          colors.push_back({idx, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL});
          desc.push_back({0, tex.format, VK_SAMPLE_COUNT_1_BIT,
                          clearColor ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD,
                          VK_ATTACHMENT_STORE_OP_STORE,
                          VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
                          clearColor ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                          VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL});
        }
        ++colorSlot;
      }
    }
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = colors.size();
    sub.pColorAttachments = colors.data();
    sub.pResolveAttachments = resolves.empty() ? nullptr : resolves.data();
    sub.pDepthStencilAttachment = t.depth ? &depth : nullptr;
    auto deps = offscreenPassDependencies(!colors.empty(), t.depth != VK_FORMAT_UNDEFINED, loadsAnyColor,
                                          storesDepthOrStencil, hasCompute);
    VkRenderPassCreateInfo rp{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rp.attachmentCount = desc.size();
    rp.pAttachments = desc.data();
    rp.subpassCount = 1;
    rp.pSubpasses = &sub;
    rp.dependencyCount = deps.size();
    rp.pDependencies = deps.data();
    if (vk_.createRenderPass(device_, &rp, nullptr, &out) != VK_SUCCESS) return false;
    auditCreatedPass(deps);
    return true;
  }

  VkRenderPass getOrCreateOffscreenPass(OffscreenFbResource &off, uint32_t key) {
    auto it = off.passVariants.find(key);
    if (it != off.passVariants.end()) return it->second;
    VkRenderPass pass = VK_NULL_HANDLE;
    if (!createOffscreenRenderPass(off, key, pass)) return off.target.pass;
    off.passVariants[key] = pass;
    return pass;
  }

  // A failed attempt drops its partial views, or every later attempt would fail on the leftovers.
  bool prepareTarget(OffscreenFbResource &off) {
    if (off.target.fb) return true;
    if (buildTarget(off)) return true;
    releaseTarget(off, false);
    return false;
  }

  bool buildTarget(OffscreenFbResource &off) {
    Target &t = off.target;
    if (off.attachments.empty()) return false;
    // The fork stores RT sample count in bits 12..14. Vulkan 1.1 has no depth resolve.
    // Keep depth-backed targets single-sampled so later depth sampling remains valid.
    unsigned sampleBits = 0;
    for (auto &a : off.attachments) {
      auto it = textures_.find(a.handle.idx);
      if (it == textures_.end()) return false;
      if (it->second.isDepth) {
        sampleBits = 0;
        break;
      }
      sampleBits = std::max(sampleBits, unsigned((it->second.flags >> 12) & 7));
    }
    if (!caps_.disableMsaa && sampleBits > 1 && sampleBits <= 4) {
      auto samples = VkSampleCountFlagBits(1u << (sampleBits - 1));
      if (colorSamples_ & samples) {
        bool supported = true;
        for (auto &a : off.attachments) {
          VkImageFormatProperties props{};
          const auto &tex = textures_.at(a.handle.idx);
          VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
          if (vk_.imageProperties(physicalDevice_, tex.format, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, usage,
                                  0, &props) != VK_SUCCESS ||
              !(props.sampleCounts & samples))
            supported = false;
        }
        if (supported) t.samples = samples;
      }
    }
    unsigned colorCount = 0;
    bool haveExtent = false;
    for (auto &a : off.attachments) {
      auto it = textures_.find(a.handle.idx);
      if (it == textures_.end()) return false;
      const auto &tex = it->second;
      if (!tex.image || !tex.attachment || tex.depth != 1 || a.mip >= tex.numMips || a.layer >= tex.numLayers)
        return false;
      const auto w = mipSize(tex.width, a.mip), h = mipSize(tex.height, a.mip);
      if (!haveExtent) {
        t.extent = {w, h};
        haveExtent = true;
      }
      if (t.extent.width != w || t.extent.height != h) return false;
      for (const auto &other : off.attachments)
        if (&a != &other && a.handle.idx == other.handle.idx && a.layer == other.layer && a.mip == other.mip)
          return false;
      VkImageViewCreateInfo iv{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
      iv.image = tex.image;
      iv.viewType = VK_IMAGE_VIEW_TYPE_2D;
      iv.format = tex.format;
      iv.subresourceRange = {aspects(tex.format), a.mip, 1, a.layer, 1};
      VkImageView view{};
      if (vk_.createImageView(device_, &iv, nullptr, &view) != VK_SUCCESS) return false;
      off.views.push_back(view);
      if (tex.isDepth) {
        if (t.depth) return false;
        t.depth = tex.format;
      } else {
        if (t.samples != VK_SAMPLE_COUNT_1_BIT) {
          auto &ms = off.multisample.emplace_back();
          ms.format = tex.format;
          ms.width = w;
          ms.height = h;
          if (!createTextureImage(ms, nullptr, 0, t.samples)) return false;
          off.views.push_back(ms.view);
          ms.view = VK_NULL_HANDLE; // off.views owns the attachment view.
        }
        ++colorCount;
      }
    }
    t.colors = colorCount;
    t.logicalExtent = t.extent;
    t.rotation = SurfaceRotation::Identity;
    if (t.colors > deviceInfo_.maxFramebufferColorAttachments || t.extent.width > limits_.maxFramebufferWidth ||
        t.extent.height > limits_.maxFramebufferHeight)
      return false;
    const VkImageAspectFlags dsAsp = aspects(t.depth);
    const uint32_t defaultKey = makeOffscreenPassKey(
        0, 0,
        (dsAsp & VK_IMAGE_ASPECT_DEPTH_BIT) ? kLoadLoad : kLoadDontCare,
        (dsAsp & VK_IMAGE_ASPECT_DEPTH_BIT) ? kStoreStore : kStoreDontCare,
        (dsAsp & VK_IMAGE_ASPECT_STENCIL_BIT) ? kLoadLoad : kLoadDontCare,
        (dsAsp & VK_IMAGE_ASPECT_STENCIL_BIT) ? kStoreStore : kStoreDontCare,
        deviceInfo_.compute && anyComputeCreated_);
    if (!createOffscreenRenderPass(off, defaultKey, t.pass)) return false;
    off.passVariants[defaultKey] = t.pass;
    VkFramebufferCreateInfo fb{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fb.renderPass = t.pass;
    fb.attachmentCount = off.views.size();
    fb.pAttachments = off.views.data();
    fb.width = t.extent.width;
    fb.height = t.extent.height;
    fb.layers = 1;
    return vk_.createFramebuffer(device_, &fb, nullptr, &t.fb) == VK_SUCCESS;
  }

  void resolveMips(VkCommandBuffer cmd, const OffscreenFbResource &off) {
    for (auto &a : off.attachments) {
      const auto &t = textures_.at(a.handle.idx);
      if (t.isDepth || a.mip || t.numMips < 2 || !(a.resolve & BGFX_RESOLVE_AUTO_GEN_MIPS)) continue;
      auto cached = optimalFeatureCache_.find(int(t.format));
      if (cached == optimalFeatureCache_.end()) {
        VkFormatProperties props{};
        vk_.getPhysicalDeviceFormatProperties(physicalDevice_, t.format, &props);
        cached = optimalFeatureCache_.emplace(int(t.format), props.optimalTilingFeatures).first;
      }
      const VkFormatFeatureFlags features = cached->second;
      const auto need = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
      if ((features & need) != need) continue;
      auto filter = features & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT
                        ? VK_FILTER_LINEAR
                        : VK_FILTER_NEAREST;
      for (unsigned i = 1; i < t.numMips; ++i) {
        VkImageBlit b{};
        b.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, i - 1, a.layer, 1};
        b.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, i, a.layer, 1};
        b.srcOffsets[1] = {int(mipSize(t.width, i - 1)), int(mipSize(t.height, i - 1)), 1};
        b.dstOffsets[1] = {int(mipSize(t.width, i)), int(mipSize(t.height, i)), 1};
        transition(cmd, t, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   i - 1, 1);
        transition(cmd, t, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, i,
                   1);
        vk_.cmdBlitImage(cmd, t.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t.image,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, filter);
        transition(cmd, t, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                   i - 1, 1);
        transition(cmd, t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, i,
                   1);
      }
    }
  }

  bool recordBlit(VkCommandBuffer cmd, const WyvernBlit &b) {
    auto si = textures_.find(b.src), di = textures_.find(b.dst);
    if (si == textures_.end() || di == textures_.end() || si == di) return false;
    auto &s = si->second, &d = di->second;
    if (!s.image || !d.image || s.format != d.format || b.srcMip >= s.numMips || b.dstMip >= d.numMips ||
        (s.depth > 1) != (d.depth > 1))
      return false;
    s.lastUse = nextSerial_;
    d.lastUse = nextSerial_;
    auto span = [](unsigned n, unsigned x, unsigned limit, unsigned y, unsigned end) {
      return x >= limit || y >= end ? 0u : std::min({n, limit - x, end - y});
    };
    const bool volume = s.depth > 1;
    unsigned z = span(b.depth, b.sz, volume ? mipSize(s.depth, b.srcMip) : s.numLayers, b.dz,
                      volume ? mipSize(d.depth, b.dstMip) : d.numLayers);
    VkImageCopy c{};
    c.srcSubresource = {aspects(s.format), b.srcMip, volume ? 0u : b.sz, volume ? 1u : z};
    c.dstSubresource = {aspects(d.format), b.dstMip, volume ? 0u : b.dz, volume ? 1u : z};
    c.srcOffset = {b.sx, b.sy, volume ? b.sz : 0};
    c.dstOffset = {b.dx, b.dy, volume ? b.dz : 0};
    c.extent = {span(b.width, b.sx, mipSize(s.width, b.srcMip), b.dx, mipSize(d.width, b.dstMip)),
                span(b.height, b.sy, mipSize(s.height, b.srcMip), b.dy, mipSize(d.height, b.dstMip)),
                volume ? z : 1};
    if (!z || !c.extent.width || !c.extent.height) return false;
    if (!formats[s.bgfxFormat].aligned(b.sx, b.sy, c.extent.width, c.extent.height, mipSize(s.width, b.srcMip),
                                       mipSize(s.height, b.srcMip)) ||
        !formats[d.bgfxFormat].aligned(b.dx, b.dy, c.extent.width, c.extent.height, mipSize(d.width, b.dstMip),
                                       mipSize(d.height, b.dstMip)))
      return false;
    transition(cmd, s, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    transition(cmd, d, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vk_.cmdCopyImage(cmd, s.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d.image,
                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    transition(cmd, s, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    transition(cmd, d, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (d.isDepth) {
      const VkImageAspectFlags asp = aspects(d.format);
      if (asp & VK_IMAGE_ASPECT_DEPTH_BIT) d.depthValid = true;
      if (asp & VK_IMAGE_ASPECT_STENCIL_BIT) d.stencilValid = true;
    }
    return true;
  }

  void readTexture(bgfx::TextureHandle handle, void *dest, uint8_t mip) override {
    auto it = textures_.find(handle.idx);
    if (!dest || it == textures_.end()) return;
    auto &t = it->second;
    if (!t.image || mip >= t.numMips || t.isDepth || t.decode || t.bgfxFormat < 34 || t.depth > 1) return;
    if (!pendingImageOps_.empty() && !flushPendingUploadsOneShot()) return;
    VkBufferImageCopy region{};
    region.imageExtent = {mipSize(t.width, mip), mipSize(t.height, mip), mipSize(t.depth, mip)};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, mip, 0, 1};
    VkDeviceSize size = VkDeviceSize(region.imageExtent.width) * region.imageExtent.height * t.bytesPerPixel;
    BufferResource staging{};
    if (!createHostVisibleBuffer(size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 0, false, nullptr, staging)) return;
    if (runOneShotCommand([&](VkCommandBuffer cmd) {
          transition(cmd, t, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
          vk_.cmdCopyImageToBuffer(cmd, t.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, staging.buffer, 1,
                                   &region);
          transition(cmd, t, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        })) {
      std::memcpy(dest, staging.mapped, size);
    }
    vk_.destroyBuffer(device_, staging.buffer, nullptr);
    freeSlice(staging.memory);
  }

  void resizeTexture(bgfx::TextureHandle _handle, uint16_t _width, uint16_t _height, uint8_t _numMips,
                     uint16_t _numLayers) override {
    if (!bgfx::isValid(_handle) || _width == 0 || _height == 0 || deviceRemoved_) return;
    auto it = textures_.find(_handle.idx);
    if (it == textures_.end() || !it->second.image) return;
    TextureResource next = it->second;
    next.storageViews = {};
    next.image = VK_NULL_HANDLE;
    next.memory = {};
    next.view = VK_NULL_HANDLE;
    next.width = _width;
    next.height = _height;
    next.numLayers = std::max<uint32_t>(1u, _numLayers) * (next.cube ? 6 : 1);
    next.numMips = std::max<unsigned>(1, _numMips);
    next.mipMask = 0;  // the new image has no uploaded levels
    destroyTexture(_handle);
    if (createTextureImage(next, nullptr, 0)) {
      textures_[_handle.idx] = next;
    } else
      reject("texture resize failed");
  }

  void overrideInternal(bgfx::TextureHandle _handle, uintptr_t _ptr) override {
    if (!bgfx::isValid(_handle)) return;
    auto &tex = textures_[_handle.idx];
    tex.external = true;
    tex.externalPtr = _ptr;
  }

  uintptr_t getInternal(bgfx::TextureHandle _handle) override {
    if (!bgfx::isValid(_handle)) return 0;
    auto it = textures_.find(_handle.idx);
    if (it == textures_.end()) return 0;
    return it->second.external ? it->second.externalPtr : reinterpret_cast<uintptr_t>(it->second.image);
  }

  void destroyTexture(bgfx::TextureHandle _handle) override {
    if (!bgfx::isValid(_handle)) return;
    auto it = textures_.find(_handle.idx);
    if (it == textures_.end()) return;
    ++descriptorEpoch_;
    if (device_ != VK_NULL_HANDLE) {
      cancelPendingImageOps(it->second.image);
      uint64_t serial = std::min(it->second.lastUse, nextSerial_ - 1);
      for (auto &kv : offscreenFbs_)
        for (auto &a : kv.second.attachments)
          if (a.handle.idx == _handle.idx) {
            serial = std::max(serial, std::min(kv.second.lastUse, nextSerial_ - 1));
            releaseTarget(kv.second, false);
            break;
          }
      if (serial > completedSerial_) {
        for (auto iv : it->second.storageViews) {
          if (iv) {
            RetiredItem item{};
            item.serial = serial;
            item.view = iv;
            retiredItems_.push_back(item);
          }
        }
        if (it->second.view != VK_NULL_HANDLE || it->second.image != VK_NULL_HANDLE ||
            it->second.memory) {
          RetiredItem item{};
          item.serial = serial;
          item.view = it->second.view;
          item.image = it->second.image;
          item.memory = it->second.memory;
          retiredItems_.push_back(item);
        }
        ++drawStats_.deferredDestroys;
      } else {
        for (auto iv : it->second.storageViews)
          if (iv) vk_.destroyImageView(device_, iv, nullptr);
        if (it->second.view != VK_NULL_HANDLE) vk_.destroyImageView(device_, it->second.view, nullptr);
        if (it->second.image != VK_NULL_HANDLE) vk_.destroyImage(device_, it->second.image, nullptr);
        if (it->second.memory) freeSlice(it->second.memory);
      }
    }
    textures_.erase(it);
  }

  void createFrameBuffer(bgfx::FrameBufferHandle _handle, uint8_t _num, const bgfx::Attachment *_attachment) override {
    if (!bgfx::isValid(_handle) || deviceRemoved_) return;
    destroyFrameBuffer(_handle);
    if (!_num || !_attachment || _num > 9) return;
    auto &fb = offscreenFbs_[_handle.idx];
    // GL framebuffer setup at 0x135ca97c skips invalid entries.
    for (unsigned i = 0; i < _num; ++i)
      if (bgfx::isValid(_attachment[i].handle)) fb.attachments.push_back(_attachment[i]);
    if (fb.attachments.empty() || !prepareTarget(fb)) reject("createFramebuffer failed");
  }

  // Window handles are resolved by the adapter against the attached game window.
  void createFrameBuffer(bgfx::FrameBufferHandle, void *, uint32_t, uint32_t,
                         bgfx::TextureFormat::Enum, bgfx::TextureFormat::Enum) override {}

  void destroyFrameBuffer(bgfx::FrameBufferHandle _handle) override {
    if (!bgfx::isValid(_handle)) return;
    auto it = offscreenFbs_.find(_handle.idx);
    if (it == offscreenFbs_.end()) return;
    releaseTarget(it->second);
    offscreenFbs_.erase(it);
  }

  void createUniform(bgfx::UniformHandle _handle, bgfx::UniformType::Enum _type, uint16_t _num, const char *_name) override {
    if (!bgfx::isValid(_handle)) return;
    UniformResource u{};
    u.type = _type;
    u.num = _num;
    u.name = _name ? _name : "";
    const uint32_t elemBytes = (_type == bgfx::UniformType::Mat4) ? 64u
                             : (_type == bgfx::UniformType::Mat3) ? 36u
                             : (_type == bgfx::UniformType::Vec4) ? 16u : 4u;
    u.data.assign(static_cast<size_t>(elemBytes) * std::max<uint16_t>(1u, _num), 0);
    if (!u.name.empty()) {
      auto [git, inserted] = uniformNameToGroup_.emplace(u.name, static_cast<uint32_t>(uniformGroupActive_.size()));
      if (inserted) uniformGroupActive_.push_back(_handle.idx);
      else uniformGroupActive_[git->second] = _handle.idx;
      u.nameGroup = git->second;
      ++uniformTableVersion_;
    }
    u.writeSeq = ++uniformWriteSeq_;
    uniforms_[_handle.idx] = std::move(u);
  }

  void destroyUniform(bgfx::UniformHandle _handle) override {
    if (!bgfx::isValid(_handle)) return;
    auto it = uniforms_.find(_handle.idx);
    if (it != uniforms_.end()) {
      if (it->second.nameGroup != UINT32_MAX) {
        if (uniformGroupActive_[it->second.nameGroup] == _handle.idx) {
          uniformGroupActive_[it->second.nameGroup] = 0xffffu;
        }
        ++uniformTableVersion_;
      }
      uniforms_.erase(it);
    }
  }

  void requestScreenShot(bgfx::FrameBufferHandle /*_handle*/, const char * /*_filePath*/) override {}
  void updateViewName(bgfx::ViewId /*_id*/, const char * /*_name*/) override {}

  void updateUniform(uint16_t _loc, const void *_data, uint32_t _size) override {
    if (!_data || _size == 0) return;
    auto it = uniforms_.find(_loc);
    if (it == uniforms_.end()) return;
    auto &u = it->second;
    // Several handles can share a name; reads go by name, so the last one written wins.
    if (u.nameGroup != UINT32_MAX && uniformGroupActive_[u.nameGroup] != _loc) {
      uniformGroupActive_[u.nameGroup] = _loc;
      ++uniformTableVersion_;
    }
    if (u.updated && u.data.size() >= _size && std::memcmp(u.data.data(), _data, _size) == 0) {
      return;
    }
    if (u.data.size() < _size) {
      u.data.resize(_size);
    }
    std::memcpy(u.data.data(), _data, _size);
    u.updated = true;
    u.writeSeq = ++uniformWriteSeq_;
  }
  void invalidateOcclusionQuery(bgfx::OcclusionQueryHandle /*_handle*/) override {}
  void setMarker(const char * /*_marker*/, uint16_t /*_len*/) override {}
  void setName(bgfx::Handle /*_handle*/, const char * /*_name*/, uint16_t /*_len*/) override {}

  void submit(bgfx::Frame * /*_render*/, bgfx::ClearQuad & /*_clearQuad*/, bgfx::TextVideoMemBlitter & /*_textVideoMemBlitter*/) override {
    // Only the versioned adapter can decode the game Frame. It calls submitViews directly.
  }

  void blitSetup(bgfx::TextVideoMemBlitter & /*_blitter*/) override {}
  void blitRender(bgfx::TextVideoMemBlitter & /*_blitter*/, uint32_t /*_numIndices*/) override {}

private:
  uint32_t findMemoryType(uint32_t typeBits, VkMemoryPropertyFlags props) const {
    for (uint32_t i = 0; i < memProps_.memoryTypeCount; ++i) {
      if ((typeBits & (1u << i)) != 0 && (memProps_.memoryTypes[i].propertyFlags & props) == props) {
        return i;
      }
    }
    return UINT32_MAX;
  }

  // Host blocks hold only buffers and the others only optimal-tiling images, so bufferImageGranularity
  // never applies.
  bool allocateSlice(const VkMemoryRequirements &mr, uint32_t type, bool host, bool pooled, MemorySlice &out) {
    const VkDeviceSize blockSize = host ? kHostBlockBytes : kImageBlockBytes;
    pooled = pooled && mr.size <= blockSize / 4;
    if (pooled) {
      for (const auto &b : memoryBlocks_) {
        VkDeviceSize offset = 0;
        if (b->type != type || b->host != host || !b->ranges.allocate(mr.size, mr.alignment, offset)) continue;
        out = {b->memory, offset, mr.size, host ? b->mapped + offset : nullptr, b.get()};
        return true;
      }
    }
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.memoryTypeIndex = type;
    mai.allocationSize = pooled ? blockSize : mr.size;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkResult result = vk_.allocateMemory(device_, &mai, nullptr, &memory);
    if (result != VK_SUCCESS && pooled) {  // no room for a whole block: take just what is needed
      pooled = false;
      mai.allocationSize = mr.size;
      result = vk_.allocateMemory(device_, &mai, nullptr, &memory);
    }
    if (result != VK_SUCCESS) return false;
    void *mapped = nullptr;
    if (host && (vk_.mapMemory(device_, memory, 0, VK_WHOLE_SIZE, 0, &mapped) != VK_SUCCESS || !mapped)) {
      vk_.freeMemory(device_, memory, nullptr);
      return false;
    }
    ++memoryAllocations_;
    out = {memory, 0, mr.size, static_cast<uint8_t *>(mapped), nullptr};
    if (pooled) {
      memoryBlocks_.push_back(std::make_unique<MemoryBlock>(
          MemoryBlock{memory, type, host, out.mapped, RangeAllocator(blockSize)}));
      out.block = memoryBlocks_.back().get();
      out.block->ranges.allocate(mr.size, mr.alignment, out.offset);
    }
    return true;
  }

  void freeSlice(const MemorySlice &slice) {
    if (!slice) return;
    if (slice.block) {
      slice.block->ranges.release(slice.offset, slice.size);
      if (!slice.block->ranges.empty()) return;
      const auto same = [&](const auto &b) { return b->type == slice.block->type && b->host == slice.block->host && b->ranges.empty(); };
      // Keep one empty block per kind so a buffer coming and going at a block boundary does not hit the driver.
      if (std::count_if(memoryBlocks_.begin(), memoryBlocks_.end(), same) == 1) return;
      memoryBlocks_.erase(std::find_if(memoryBlocks_.begin(), memoryBlocks_.end(),
                                       [&](const auto &b) { return b.get() == slice.block; }));
    }
    vk_.freeMemory(device_, slice.memory, nullptr);  // also unmaps
    --memoryAllocations_;
  }

  bool createHostVisibleBuffer(VkDeviceSize size,
                               VkBufferUsageFlags usage,
                               uint16_t flags,
                               bool dynamic,
                               const void *initialData,
                               BufferResource &out) {
    VkBufferCreateInfo bci{};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = size;
    VkBufferUsageFlags createUsage = usage;
    if (createUsage & (VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT))
      createUsage |= VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
    if (createUsage & VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)
      createUsage |= VK_BUFFER_USAGE_TRANSFER_DST_BIT;  // staged updates
    bci.usage = createUsage;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    if (vk_.createBuffer(device_, &bci, nullptr, &out.buffer) != VK_SUCCESS) {
      fail("vkCreateBuffer failed");
      return false;
    }

    VkMemoryRequirements mr{};
    vk_.getBufferMemoryRequirements(device_, out.buffer, &mr);
    uint32_t memType = findMemoryType(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);

    if (memType == UINT32_MAX) {
      vk_.destroyBuffer(device_, out.buffer, nullptr);
      out.buffer = VK_NULL_HANDLE;
      fail("No HOST_VISIBLE Vulkan memory type available for buffer");
      return false;
    }

    if (!allocateSlice(mr, memType, true, true, out.memory)) {
      vk_.destroyBuffer(device_, out.buffer, nullptr);
      out.buffer = VK_NULL_HANDLE;
      fail("vkAllocateMemory failed for buffer");
      return false;
    }

    if (vk_.bindBufferMemory(device_, out.buffer, out.memory.memory, out.memory.offset) != VK_SUCCESS) {
      freeSlice(out.memory);
      vk_.destroyBuffer(device_, out.buffer, nullptr);
      out.memory = {};
      out.buffer = VK_NULL_HANDLE;
      fail("vkBindBufferMemory failed");
      return false;
    }

    out.size = size;
    out.usage = usage;
    out.flags = flags;
    out.dynamic = dynamic;
    out.mapped = out.memory.mapped;

    if (initialData && !uploadToBuffer(out, 0, size, initialData)) {
      vk_.destroyBuffer(device_, out.buffer, nullptr);
      freeSlice(out.memory);
      return fail("buffer upload failed");
    }
    return true;
  }

  void markBufferUse(BufferAllocation &buf, VkPipelineStageFlags stage) {
    if (buf.lastUse <= completedSerial_) buf.usedStages = 0;
    buf.usedStages |= stage;
    buf.lastUse = nextSerial_;
  }

  // One graphics queue. Only a fence for the last submission referencing
  // this allocation can still matter. Track serials because fences recycle.
  FrameSync *pendingUse(const BufferAllocation &buf) {
    // A failed recording can stamp an allocation without submitting. In
    // that case retire against the last successful submission instead.
    const auto serial = std::min(buf.lastUse, nextSerial_ - 1);
    if (serial > completedSerial_) {
      for (auto &fs : frames_) {
        if (fs.serial != serial) continue;
        if (vk_.getFenceStatus && vk_.getFenceStatus(device_, fs.inFlight) == VK_SUCCESS) {
          completedSerial_ = std::max(completedSerial_, fs.serial);
          return nullptr;
        }
        return &fs;
      }
    }
    return nullptr;
  }

  bool uploadToBuffer(BufferResource &buf, VkDeviceSize offset, VkDeviceSize size, const void *src,
                      bool discard = false) {
    if (!src || !size || offset + size > buf.size || deviceRemoved_) return false;
    // A whole or discarding update replaces every queued byte; older copies must not land on top of it.
    if (discard || size == buf.size) {
      cancelBufferCopies(buf);
      cancelBufferCopies(buf.spare);
    }
    // GL orphans transient storage before uploading its used prefix.
    // Alternate only while the GPU still reads the buffer, preserving partial updates in place.
    if (buf.dynamic && (discard || size == buf.size) && pendingUse(buf)) {
      // submitViews waits for this frame slot next anyway. Waiting first leaves only the last frame in flight,
      // so one spare is always free and no staging copy is needed. A slot whose submit failed has an
      // unsignaled fence, but its serial is already complete.
      FrameSync &fs = frames_[frameIndex_];
      if (fs.serial > completedSerial_) {
        const int64_t t0 = clockNs();
        if (vk_.waitForFences(device_, 1, &fs.inFlight, VK_TRUE, UINT64_MAX) == VK_SUCCESS)
          completedSerial_ = std::max(completedSerial_, fs.serial);
        drawStats_.fenceNs += clockNs() - t0;
      }
      if (pendingUse(buf)) {
        if (!buf.spare.buffer) {
          BufferResource fresh{};
          if (!createHostVisibleBuffer(buf.size, buf.usage, buf.flags, true, nullptr, fresh)) return false;
          buf.spare = fresh;
        }
        std::swap(static_cast<BufferAllocation &>(buf), buf.spare);
      }
    }
    // Waiting here for the GPU to drop the previous frame serialises CPU and GPU (the in-world
    // ~90 FPS ceiling). Copy through the staging ring at the top of the next frame instead. Once a
    // copy is queued, later writes must queue behind it or the older copy would overwrite them.
    const bool queued = hasQueuedCopies(buf);
    if (queued || pendingUse(buf)) {
      if (buf.dynamic && stageBufferUpdate(buf, offset, size, src)) return true;
      if (deviceRemoved_) return false;
      if (hasQueuedCopies(buf) && !flushPendingUploadsOneShot()) return false;
    }
    if (auto *fs = pendingUse(buf)) {
      ++drawStats_.bufWaits;
      if (vk_.waitForFences(device_, 1, &fs->inFlight, VK_TRUE, UINT64_MAX) != VK_SUCCESS)
        return fail("buffer synchronization failed");
      completedSerial_ = fs->serial;
    }
    std::memcpy(buf.mapped + offset, src, static_cast<size_t>(size));
    return true;
  }

  bool hasQueuedCopies(const BufferAllocation &buf) const {
    return buf.buffer && buf.copyEpoch == bufferCopyEpoch_;
  }

  void cancelBufferCopies(BufferAllocation &buf) {
    if (!hasQueuedCopies(buf)) return;
    const VkBuffer dst = buf.buffer;
    pendingBufferCopies_.erase(std::remove_if(pendingBufferCopies_.begin(), pendingBufferCopies_.end(),
                                              [dst](const PendingBufferCopy &c) { return c.dst == dst; }),
                               pendingBufferCopies_.end());
    buf.copyEpoch = 0;
  }

  bool stageBufferUpdate(BufferResource &buf, VkDeviceSize offset, VkDeviceSize size, const void *src) {
    VkBuffer staging = VK_NULL_HANDLE;
    VkDeviceSize stagingOffset = 0;
    uint8_t *dst = nullptr;
    // May drain the queue through a one-shot submit; ordering still holds since that completes first.
    if (!allocStaging(size, staging, stagingOffset, dst)) return false;
    std::memcpy(dst, src, static_cast<size_t>(size));
    VkBufferUsageFlags usage = buf.usage;
    const VkPipelineStageFlags prevStages = buf.lastUse > completedSerial_ ? buf.usedStages : 0;
    if ((buf.flags & (BGFX_BUFFER_COMPUTE_READ | BGFX_BUFFER_COMPUTE_WRITE)) ||
        (prevStages & (VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT)))
      usage |= VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    if ((buf.flags & BGFX_BUFFER_DRAW_INDIRECT) || (prevStages & VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT))
      usage |= VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
    pendingBufferCopies_.push_back({staging, buf.buffer, stagingOffset, offset, size, usage, prevStages});
    buf.copyEpoch = bufferCopyEpoch_;
    // The copy executes in the frame recorded next; direct writes must wait for that frame.
    markBufferUse(buf, VK_PIPELINE_STAGE_TRANSFER_BIT);
    ++drawStats_.bufStaged;
    return true;
  }

  // Buffer copies have no offset/size alignment rule (unlike vkCmdUpdateBuffer/FillBuffer).
  void recordBufferCopies(VkCommandBuffer cmd) {
    if (pendingBufferCopies_.empty()) return;
    const auto barriers =
        computeBufferCopyBarriers(pendingBufferCopies_.data(), pendingBufferCopies_.size(), deviceInfo_.compute);
    if (barriers.preSrcStages) {
      VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      // Earlier reads need only an execution dependency; shader/transfer writes need memory too.
      mb.srcAccessMask = barriers.preSrcAccess;
      mb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      vk_.cmdPipelineBarrier(cmd, barriers.preSrcStages, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                             barriers.preSrcAccess ? 1u : 0u, barriers.preSrcAccess ? &mb : nullptr,
                             0, nullptr, 0, nullptr);
    }
    // Copies in one batch may run concurrently. Split batches where a later copy overlaps an earlier one.
    size_t batchStart = 0;
    for (size_t i = 0; i < pendingBufferCopies_.size(); ++i) {
      const auto &c = pendingBufferCopies_[i];
      for (size_t j = batchStart; j < i; ++j) {
        const auto &b = pendingBufferCopies_[j];
        if (b.dst == c.dst && b.dstOffset < c.dstOffset + c.size && c.dstOffset < b.dstOffset + b.size) {
          VkMemoryBarrier ww{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
          ww.srcAccessMask = ww.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
          vk_.cmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &ww,
                                 0, nullptr, 0, nullptr);
          batchStart = i;
          break;
        }
      }
      const VkBufferCopy region{c.srcOffset, c.dstOffset, c.size};
      vk_.cmdCopyBuffer(cmd, c.src, c.dst, 1, &region);
    }
    VkMemoryBarrier post{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    post.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    post.dstAccessMask = barriers.postDstAccess;
    vk_.cmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, barriers.postDstStages, 0, 1, &post,
                           0, nullptr, 0, nullptr);
    pendingBufferCopies_.clear();
    ++bufferCopyEpoch_;
  }

  void freeBuffer(const BufferAllocation &buf) {
    vk_.destroyBuffer(device_, buf.buffer, nullptr);
    freeSlice(buf.memory);
  }

  void destroyBufferEntry(FlatHandleTable<BufferResource> &map, uint16_t idx) {
    auto it = map.find(idx);
    if (it == map.end()) return;
    if (it->second.usedAsDescriptor) ++descriptorEpoch_;
    cancelBufferCopies(it->second);
    cancelBufferCopies(it->second.spare);
    auto retire = [&](const BufferAllocation &buf) {
      if (auto *fs = pendingUse(buf))
        fs->retired.push_back(buf);
      else
        freeBuffer(buf);
    };
    retire(it->second);
    if (it->second.spare.buffer) retire(it->second.spare);
    map.erase(it);
  }

  VkFormat chooseDepthFormat() const {
    const VkFormat candidates[] = {
        VK_FORMAT_D24_UNORM_S8_UINT,
        VK_FORMAT_D32_SFLOAT_S8_UINT,
        VK_FORMAT_D32_SFLOAT,
        VK_FORMAT_D16_UNORM,
    };
    for (VkFormat fmt : candidates) {
      VkFormatProperties props{};
      vk_.getPhysicalDeviceFormatProperties(physicalDevice_, fmt, &props);
      if ((props.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0) {
        return fmt;
      }
    }
    return VK_FORMAT_UNDEFINED;
  }

  enum class SwapchainCreateResult {
    Ok,
    SurfaceLost,
    Failed,
  };

  VkResult querySurfaceCapabilities(VkSurfaceCapabilitiesKHR &out,
                                    VkSurfaceTransformFlagsKHR *driverSupportedOut = nullptr) const {
    const VkResult vr = vk_.getPhysicalDeviceSurfaceCapabilitiesKHR(physicalDevice_, surface_, &out);
    if (driverSupportedOut) *driverSupportedOut = out.supportedTransforms;
#if !defined(__ANDROID__)
    if (vr == VK_SUCCESS && window_) {
      if (window_->currentTransform)
        out.currentTransform = static_cast<VkSurfaceTransformFlagBitsKHR>(window_->currentTransform);
      if (window_->supportedTransforms)
        out.supportedTransforms = window_->supportedTransforms;
    }
#endif
    return vr;
  }

  SwapchainCreateResult createSwapchainResources(uint32_t reqWidth, uint32_t reqHeight, bool resize = false) {
    VkSurfaceCapabilitiesKHR scaps{};
    VkSurfaceTransformFlagsKHR driverSupportedTransforms = 0;
    VkResult vr = querySurfaceCapabilities(scaps, &driverSupportedTransforms);
    if (vr == VK_ERROR_SURFACE_LOST_KHR || vr == VK_ERROR_OUT_OF_DATE_KHR) {
      surfaceLostDetail_ = std::string("vkGetPhysicalDeviceSurfaceCapabilitiesKHR failed: ") + vkResultName(vr);
      return SwapchainCreateResult::SurfaceLost;
    }
    if (vr != VK_SUCCESS) {
      setLastError(std::string("vkGetPhysicalDeviceSurfaceCapabilitiesKHR failed: ") + vkResultName(vr));
      return SwapchainCreateResult::Failed;
    }

    const VkSurfaceTransformFlagBitsKHR preTransform =
        choosePreTransform(scaps.currentTransform, scaps.supportedTransforms);
    const SurfaceRotation rotation = toSurfaceRotation(preTransform);
    const bool swapped = isSwappedRotation(rotation);

    VkExtent2D logicalExtent = scaps.currentExtent;
    if (logicalExtent.width == UINT32_MAX || logicalExtent.height == UINT32_MAX) {
      uint32_t w = reqWidth;
      uint32_t h = reqHeight;
#if defined(__ANDROID__)
      if ((w == 0 || h == 0) && window_) {
        const auto nativeW = ANativeWindow_getWidth(window_);
        const auto nativeH = ANativeWindow_getHeight(window_);
        if (nativeW <= 0 || nativeH <= 0) {
          surfaceLostDetail_ = "native window has no drawable extent";
          return SwapchainCreateResult::SurfaceLost;
        }
        w = nativeW;
        h = nativeH;
      }
#endif
      if (w == 0) w = 1280;
      if (h == 0) h = 720;
      logicalExtent = {w, h};
    }
    if (logicalExtent.width == 0 || logicalExtent.height == 0) {
      surfaceLostDetail_ = "zero surface extent";
      return SwapchainCreateResult::SurfaceLost;
    }

    VkExtent2D extent = swapped ? VkExtent2D{logicalExtent.height, logicalExtent.width} : logicalExtent;
    extent.width = std::clamp(extent.width, scaps.minImageExtent.width, scaps.maxImageExtent.width);
    extent.height = std::clamp(extent.height, scaps.minImageExtent.height, scaps.maxImageExtent.height);
    if (extent.width == 0 || extent.height == 0) {
      surfaceLostDetail_ = "zero surface extent";
      return SwapchainCreateResult::SurfaceLost;
    }
    logicalExtent = swapped ? VkExtent2D{extent.height, extent.width} : extent;

    // A logical render scale change need not rebuild a fixed-size surface.
    // Avoid Android's gralloc format probes and retain compatible pipelines.
    if (resize && swapchain_ && extent.width == swapchainExtent_.width &&
        extent.height == swapchainExtent_.height && logicalExtent.width == logicalExtent_.width &&
        logicalExtent.height == logicalExtent_.height && preTransform == swapchainPreTransform_ &&
        scaps.currentTransform == swapchainTransform_)
      return SwapchainCreateResult::Ok;
    if (swapchain_ && vk_.deviceWaitIdle(device_) != VK_SUCCESS) return SwapchainCreateResult::Failed;
    if (swapchain_) {
      completedSerial_ = std::max(completedSerial_, nextSerial_ > 1 ? nextSerial_ - 1 : 0);
      reapRetired(completedSerial_);
      reclaimStaging(completedSerial_);
    }
    pendingPresent_ = false;

    uint32_t fmtCount = 0;
    vr = vk_.getPhysicalDeviceSurfaceFormatsKHR(physicalDevice_, surface_, &fmtCount, nullptr);
    if (vr == VK_ERROR_SURFACE_LOST_KHR) {
      surfaceLostDetail_ = std::string("vkGetPhysicalDeviceSurfaceFormatsKHR failed: ") + vkResultName(vr);
      return SwapchainCreateResult::SurfaceLost;
    }
    if (vr != VK_SUCCESS || fmtCount == 0) {
      setLastError("Android VkSurfaceKHR reported zero surface formats");
      return SwapchainCreateResult::Failed;
    }
    std::vector<VkSurfaceFormatKHR> fmts(fmtCount);
    vr = vk_.getPhysicalDeviceSurfaceFormatsKHR(physicalDevice_, surface_, &fmtCount, fmts.data());
    if (vr == VK_ERROR_SURFACE_LOST_KHR) {
      surfaceLostDetail_ = std::string("vkGetPhysicalDeviceSurfaceFormatsKHR failed: ") + vkResultName(vr);
      return SwapchainCreateResult::SurfaceLost;
    }

    if (vr != VK_SUCCESS || !fmtCount) {
      setLastError("Failed to enumerate surface formats");
      return SwapchainCreateResult::Failed;
    }
    const auto chosenFmt = chooseSurfaceFormat(fmts.data(), fmtCount, srgb_);
    if (chosenFmt.format == VK_FORMAT_UNDEFINED) {
      setLastError("Surface has no usable color format");
      return SwapchainCreateResult::Failed;
    }

    uint32_t pmCount = 0;
    vr = vk_.getPhysicalDeviceSurfacePresentModesKHR(physicalDevice_, surface_, &pmCount, nullptr);
    if (vr == VK_ERROR_SURFACE_LOST_KHR) {
      surfaceLostDetail_ = std::string("vkGetPhysicalDeviceSurfacePresentModesKHR failed: ") + vkResultName(vr);
      return SwapchainCreateResult::SurfaceLost;
    }
    if (vr != VK_SUCCESS) return SwapchainCreateResult::Failed;
    std::vector<VkPresentModeKHR> pms(pmCount);
    if (pmCount > 0) {
      vr = vk_.getPhysicalDeviceSurfacePresentModesKHR(physicalDevice_, surface_, &pmCount, pms.data());
      if (vr == VK_ERROR_SURFACE_LOST_KHR) {
        surfaceLostDetail_ = std::string("vkGetPhysicalDeviceSurfacePresentModesKHR failed: ") + vkResultName(vr);
        return SwapchainCreateResult::SurfaceLost;
      }
      if (vr != VK_SUCCESS) return SwapchainCreateResult::Failed;
      pms.resize(pmCount);
    }

    VkPresentModeKHR chosenPm = VK_PRESENT_MODE_FIFO_KHR;
    if (!caps_.vsync) {
      for (auto pm : pms) {
        if (pm == VK_PRESENT_MODE_MAILBOX_KHR) {
          chosenPm = pm;
          break;
        }
        if (pm == VK_PRESENT_MODE_IMMEDIATE_KHR) {
          chosenPm = pm;
        }
      }
    }
    std::string modes;
    for (auto pm : pms) modes += " " + std::to_string(pm);
    logInfo("present mode using=" + std::to_string(chosenPm) + " supported=" + modes +
            " (0 immediate, 1 mailbox, 2 fifo, 3 fifo relaxed)");

    uint32_t imageCount = scaps.minImageCount + 1;
    if (scaps.maxImageCount > 0 && imageCount > scaps.maxImageCount) {
      imageCount = scaps.maxImageCount;
    }
    imageCount = std::min<uint32_t>(imageCount, kMaxSwapchainImages);

    VkCompositeAlphaFlagBitsKHR compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if (scaps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR) {
      compositeAlpha = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    } else if (scaps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) {
      compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    } else if (scaps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR) {
      compositeAlpha = VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR;
    } else if (scaps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR) {
      compositeAlpha = VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR;
    }

    VkSwapchainKHR oldSwapchain = swapchain_;
    VkSwapchainCreateInfoKHR sci{};
    sci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    sci.surface = surface_;
    sci.minImageCount = imageCount;
    sci.imageFormat = chosenFmt.format;
    sci.imageColorSpace = chosenFmt.colorSpace;
    sci.imageExtent = extent;
    sci.imageArrayLayers = 1;
    sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    // TRANSFER_SRC can disable framebuffer compression on Mali; only request it for the debug/test
    // readback path (WYVERN_VK_READBACK=1).
    const char *readbackEnv = std::getenv("WYVERN_VK_READBACK");
    const bool hasTransferSrc = readbackEnv && *readbackEnv == '1' &&
                                (scaps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;
    if (hasTransferSrc) {
      sci.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    }
    VkFormatProperties sceneProps{};
    vk_.getPhysicalDeviceFormatProperties(physicalDevice_, chosenFmt.format, &sceneProps);
    constexpr auto blitFeatures = VK_FORMAT_FEATURE_BLIT_DST_BIT | VK_FORMAT_FEATURE_BLIT_SRC_BIT |
                                  VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    canScale_ = (scaps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT) &&
                          (sceneProps.optimalTilingFeatures & blitFeatures) == blitFeatures;
    // Only while render scale needs the blit: some Mali drivers drop framebuffer compression for this usage.
    if (canScale_ && sceneBlit_) sci.imageUsage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    uint32_t qfIndices[2] = {graphicsFamily_, presentFamily_};
    if (graphicsFamily_ != presentFamily_) {
      sci.imageSharingMode = VK_SHARING_MODE_CONCURRENT;
      sci.queueFamilyIndexCount = 2;
      sci.pQueueFamilyIndices = qfIndices;
    } else {
      sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    }
    // Pre-rotate backbuffer draws for pure rotations (0/90/180/270) so SurfaceFlinger scans
    // out directly instead of GPU-rotating every frame; fall back to IDENTITY otherwise.
#if defined(__ANDROID__)
    sci.preTransform = preTransform;
#else
    sci.preTransform = (driverSupportedTransforms & preTransform)
                           ? preTransform
                           : VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
#endif
    createdSurfaceTransform_ = scaps.currentTransform;
    createdSurfaceExtent_ = scaps.currentExtent;
    logInfo("swapchain transform current=" + std::to_string(scaps.currentTransform) +
            " supported=" + std::to_string(scaps.supportedTransforms) +
            " using=" + std::to_string(preTransform) + " logical=" + std::to_string(logicalExtent.width) +
            "x" + std::to_string(logicalExtent.height) + " extent=" + std::to_string(extent.width) +
            "x" + std::to_string(extent.height));
    sci.compositeAlpha = compositeAlpha;
    sci.presentMode = chosenPm;
    sci.clipped = VK_TRUE;
    sci.oldSwapchain = oldSwapchain;

    VkSwapchainKHR newSwapchain = VK_NULL_HANDLE;
    vr = vk_.createSwapchainKHR(device_, &sci, nullptr, &newSwapchain);
    if (vr == VK_ERROR_SURFACE_LOST_KHR || vr == VK_ERROR_OUT_OF_DATE_KHR ||
        vr == VK_ERROR_NATIVE_WINDOW_IN_USE_KHR || vr == VK_ERROR_INITIALIZATION_FAILED) {
      surfaceLostDetail_ = std::string("vkCreateSwapchainKHR failed: ") + vkResultName(vr);
      return SwapchainCreateResult::SurfaceLost;
    }
    if (vr != VK_SUCCESS) {
      setLastError(std::string("vkCreateSwapchainKHR failed: ") + vkResultName(vr));
      return SwapchainCreateResult::Failed;
    }

    destroySwapchainViewsAndPass();
    if (oldSwapchain != VK_NULL_HANDLE) {
      vk_.destroySwapchainKHR(device_, oldSwapchain, nullptr);
    }

    swapchain_ = newSwapchain;
    swapchainTransform_ = scaps.currentTransform;
    swapchainPreTransform_ = preTransform;
    swapchainRotation_ = rotation;
    swapchainTransferSrc_ = hasTransferSrc;
    swapchainFormat_ = chosenFmt.format;
    swapchainExtent_ = extent;
    logicalExtent_ = logicalExtent;
    lastSwapchainImageValid_ = false;

    uint32_t actualImages = 0;
    vr = vk_.getSwapchainImagesKHR(device_, swapchain_, &actualImages, nullptr);
    if (vr == VK_ERROR_SURFACE_LOST_KHR) {
      surfaceLostDetail_ = std::string("vkGetSwapchainImagesKHR failed: ") + vkResultName(vr);
      return SwapchainCreateResult::SurfaceLost;
    }
    if (vr != VK_SUCCESS || !actualImages) return SwapchainCreateResult::Failed;
    swapchainImages_.resize(actualImages);
    vr = vk_.getSwapchainImagesKHR(device_, swapchain_, &actualImages, swapchainImages_.data());
    if (vr == VK_ERROR_SURFACE_LOST_KHR) {
      surfaceLostDetail_ = std::string("vkGetSwapchainImagesKHR failed: ") + vkResultName(vr);
      return SwapchainCreateResult::SurfaceLost;
    }
    if (vr != VK_SUCCESS) return SwapchainCreateResult::Failed;
    renderFinished_.resize(actualImages, VK_NULL_HANDLE);
    VkSemaphoreCreateInfo sem{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (auto &s : renderFinished_)
      if (vk_.createSemaphore(device_, &sem, nullptr, &s) != VK_SUCCESS) return SwapchainCreateResult::Failed;

    swapchainViews_.resize(actualImages, VK_NULL_HANDLE);
    for (uint32_t i = 0; i < actualImages; ++i) {
      VkImageViewCreateInfo ivci{};
      ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
      ivci.image = swapchainImages_[i];
      ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
      ivci.format = swapchainFormat_;
      ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      ivci.subresourceRange.levelCount = 1;
      ivci.subresourceRange.layerCount = 1;
      vr = vk_.createImageView(device_, &ivci, nullptr, &swapchainViews_[i]);
      if (vr != VK_SUCCESS) {
        setLastError(std::string("vkCreateImageView failed for swapchain image: ") + vkResultName(vr));
        return SwapchainCreateResult::Failed;
      }
    }

    // Optional depth attachment for classic Vulkan 1.1 render pass.
    depthFormat_ = chooseDepthFormat();
    if (depthFormat_ != VK_FORMAT_UNDEFINED) {
      VkImageCreateInfo ici{};
      ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
      ici.imageType = VK_IMAGE_TYPE_2D;
      ici.format = depthFormat_;
      ici.extent = {extent.width, extent.height, 1};
      ici.mipLevels = 1;
      ici.arrayLayers = 1;
      ici.samples = VK_SAMPLE_COUNT_1_BIT;
      ici.tiling = VK_IMAGE_TILING_OPTIMAL;
      ici.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
      ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
      ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

      if (vk_.createImage(device_, &ici, nullptr, &depthImage_) == VK_SUCCESS) {
        VkMemoryRequirements mr{};
        vk_.getImageMemoryRequirements(device_, depthImage_, &mr);
        uint32_t memType = findMemoryType(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (memType == UINT32_MAX) memType = findMemoryType(mr.memoryTypeBits, 0);
        VkMemoryAllocateInfo mai{};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = memType;
        if (memType != UINT32_MAX && vk_.allocateMemory(device_, &mai, nullptr, &depthMemory_) == VK_SUCCESS &&
            vk_.bindImageMemory(device_, depthImage_, depthMemory_, 0) == VK_SUCCESS) {
          VkImageViewCreateInfo dvci{};
          dvci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
          dvci.image = depthImage_;
          dvci.viewType = VK_IMAGE_VIEW_TYPE_2D;
          dvci.format = depthFormat_;
          dvci.subresourceRange.aspectMask = aspects(depthFormat_);
          dvci.subresourceRange.levelCount = 1;
          dvci.subresourceRange.layerCount = 1;
          if (vk_.createImageView(device_, &dvci, nullptr, &depthView_) != VK_SUCCESS) {
            depthFormat_ = VK_FORMAT_UNDEFINED;
          }
        } else {
          depthFormat_ = VK_FORMAT_UNDEFINED;
        }
      } else {
        depthFormat_ = VK_FORMAT_UNDEFINED;
      }
    }
    if (!depthView_) return SwapchainCreateResult::Failed;

    // Classic Vulkan 1.1 VkRenderPass (no VK_KHR_dynamic_rendering needed).
    const VkImageAspectFlags dsAsp = aspects(depthFormat_);
    const uint32_t defaultFirstKey = makeSwapchainPassKey(
        kLoadClear, /*finalPresent=*/true, /*isFirstBbPass=*/true,
        (dsAsp & VK_IMAGE_ASPECT_DEPTH_BIT) ? kLoadClear : kLoadDontCare, kStoreDontCare,
        (dsAsp & VK_IMAGE_ASPECT_STENCIL_BIT) ? kLoadClear : kLoadDontCare, kStoreDontCare);
    if (!createSwapchainRenderPass(defaultFirstKey, renderPass_)) return SwapchainCreateResult::Failed;
    swapchainPassVariants_[defaultFirstKey] = renderPass_;

    // Canonical compatible render pass for pipeline keys and conservative mid-frame resume.
    const uint32_t defaultResumeKey = makeSwapchainPassKey(
        kLoadLoad, /*finalPresent=*/true, /*isFirstBbPass=*/false,
        (dsAsp & VK_IMAGE_ASPECT_DEPTH_BIT) ? kLoadLoad : kLoadDontCare,
        (dsAsp & VK_IMAGE_ASPECT_DEPTH_BIT) ? kStoreStore : kStoreDontCare,
        (dsAsp & VK_IMAGE_ASPECT_STENCIL_BIT) ? kLoadLoad : kLoadDontCare,
        (dsAsp & VK_IMAGE_ASPECT_STENCIL_BIT) ? kStoreStore : kStoreDontCare);
    if (!createSwapchainRenderPass(defaultResumeKey, resumePass_)) return SwapchainCreateResult::Failed;
    swapchainPassVariants_[defaultResumeKey] = resumePass_;

    const uint32_t attCount = (depthFormat_ != VK_FORMAT_UNDEFINED && depthView_ != VK_NULL_HANDLE) ? 2u : 1u;
    framebuffers_.resize(actualImages, VK_NULL_HANDLE);
    for (uint32_t i = 0; i < actualImages; ++i) {
      VkImageView fbViews[2] = {swapchainViews_[i], depthView_};
      VkFramebufferCreateInfo fbci{};
      fbci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
      fbci.renderPass = renderPass_;
      fbci.attachmentCount = attCount;
      fbci.pAttachments = fbViews;
      fbci.width = extent.width;
      fbci.height = extent.height;
      fbci.layers = 1;
      vr = vk_.createFramebuffer(device_, &fbci, nullptr, &framebuffers_[i]);
      if (vr != VK_SUCCESS) {
        setLastError(std::string("vkCreateFramebuffer failed: ") + vkResultName(vr));
        return SwapchainCreateResult::Failed;
      }
    }

    deviceInfo_.headless = false;
    deviceInfo_.swapchainWidth = logicalExtent.width;
    deviceInfo_.swapchainHeight = logicalExtent.height;
    deviceInfo_.swapchainPhysicalWidth = extent.width;
    deviceInfo_.swapchainPhysicalHeight = extent.height;
    deviceInfo_.swapchainPreTransform = static_cast<uint32_t>(preTransform);
    deviceInfo_.swapchainImageCount = actualImages;
    deviceInfo_.swapchainFormat = static_cast<uint32_t>(swapchainFormat_);
    deviceInfo_.swapchainPresentMode = static_cast<uint32_t>(chosenPm);
    return SwapchainCreateResult::Ok;
  }

  bool createDefaultSampler() {
    VkSamplerCreateInfo sci{};
    sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sci.magFilter = VK_FILTER_LINEAR;
    sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.maxLod = VK_LOD_CLAMP_NONE;
    if (vk_.createSampler(device_, &sci, nullptr, &defaultSampler_) != VK_SUCCESS) {
      setLastError("vkCreateSampler failed");
      return false;
    }
    return true;
  }

  bool createFallbackTexture() {
    fallbackTex_.format = VK_FORMAT_R8G8B8A8_UNORM;
    fallbackTex_.width = 1;
    fallbackTex_.height = 1;
    fallbackTex_.depth = 1;
    fallbackTex_.numMips = 1;
    fallbackTex_.numLayers = 1;
    fallbackTex_.bytesPerPixel = 4;
    fallbackTex_.isDepth = false;
    const uint8_t white[4] = {255, 255, 255, 255};
    return createTextureImage(fallbackTex_, white, sizeof(white));
  }

  bool runOneShotCommand(const std::function<void(VkCommandBuffer)> &fn) {
    VkCommandBufferAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    ai.commandPool = commandPool_;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    if (vk_.allocateCommandBuffers(device_, &ai, &cmd) != VK_SUCCESS) return false;

    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VkResult vr = vk_.beginCommandBuffer(cmd, &bi);
    if (vr == VK_SUCCESS) {
      fn(cmd);
      vr = vk_.endCommandBuffer(cmd);
    }

    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    if (vr == VK_SUCCESS) vr = vk_.queueSubmit(graphicsQueue_, 1, &si, VK_NULL_HANDLE);
    if (vr == VK_SUCCESS) {
      ++drawStats_.syncWaits;
      vr = vk_.queueWaitIdle(graphicsQueue_);
    }
    vk_.freeCommandBuffers(device_, commandPool_, 1, &cmd);
    return vr == VK_SUCCESS;
  }

  void reapRetired(uint64_t upToSerial) {
    if (retiredItems_.empty() || device_ == VK_NULL_HANDLE) return;
    size_t write = 0;
    for (size_t i = 0; i < retiredItems_.size(); ++i) {
      const auto &item = retiredItems_[i];
      if (item.serial > upToSerial) {
        if (write != i) retiredItems_[write] = item;
        ++write;
        continue;
      }
      if (item.pipeline != VK_NULL_HANDLE) vk_.destroyPipeline(device_, item.pipeline, nullptr);
      if (item.fb != VK_NULL_HANDLE) vk_.destroyFramebuffer(device_, item.fb, nullptr);
      if (item.pass != VK_NULL_HANDLE) vk_.destroyRenderPass(device_, item.pass, nullptr);
      if (item.pipeLayout != VK_NULL_HANDLE) vk_.destroyPipelineLayout(device_, item.pipeLayout, nullptr);
      if (item.descLayout != VK_NULL_HANDLE) vk_.destroyDescriptorSetLayout(device_, item.descLayout, nullptr);
      if (item.shaderModule != VK_NULL_HANDLE) vk_.destroyShaderModule(device_, item.shaderModule, nullptr);
      if (item.view != VK_NULL_HANDLE) vk_.destroyImageView(device_, item.view, nullptr);
      if (item.image != VK_NULL_HANDLE) vk_.destroyImage(device_, item.image, nullptr);
      if (item.memory) freeSlice(item.memory);
      if (item.buffer.buffer != VK_NULL_HANDLE) freeBuffer(item.buffer);
    }
    retiredItems_.resize(write);
  }

  void reclaimStaging(uint64_t upToSerial) {
    while (!stagingSlices_.empty() && stagingSlices_.front().serial != 0 &&
           stagingSlices_.front().serial <= upToSerial) {
      stagingSlices_.pop_front();
    }
    if (stagingSlices_.empty()) {
      stagingWrite_ = 0;
    }
  }

  bool ensureStagingRing() {
    if (stagingRing_.buffer != VK_NULL_HANDLE) return true;
    BufferResource ring{};
    if (!createHostVisibleBuffer(kStagingRingCapacity, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, 0, true, nullptr, ring))
      return false;
    stagingRing_ = ring;
    stagingWrite_ = 0;
    return true;
  }

  // Allocates `bytes` from the persistent staging ring, or falls back to a one-off host buffer
  // retired when the submitting frame completes. Never waits on the GPU.
  bool allocStaging(VkDeviceSize bytes, VkBuffer &outBuffer, VkDeviceSize &outOffset, uint8_t *&outPtr) {
    constexpr VkDeviceSize kAlign = 16;
    const VkDeviceSize alignedBytes = (bytes + kAlign - 1) & ~(kAlign - 1);
    reclaimStaging(completedSerial_);
    if (alignedBytes <= kStagingRingCapacity && ensureStagingRing()) {
      auto alignUp = [](VkDeviceSize v) { return (v + kAlign - 1) & ~(kAlign - 1); };
      VkDeviceSize chosen = UINT64_MAX;
      if (stagingSlices_.empty()) {
        chosen = 0;
      } else {
        const VkDeviceSize head = stagingSlices_.front().offset;
        const VkDeviceSize tail = stagingWrite_;
        if (tail > head) {
          const VkDeviceSize a = alignUp(tail);
          if (a + alignedBytes <= kStagingRingCapacity) chosen = a;
          else if (alignedBytes <= head) chosen = 0;
        } else {
          const VkDeviceSize a = alignUp(tail);
          if (a + alignedBytes <= head) chosen = a;
        }
      }
      if (chosen != UINT64_MAX) {
        stagingSlices_.push_back(StagingSlice{chosen, alignedBytes, 0});
        stagingWrite_ = chosen + alignedBytes;
        outBuffer = stagingRing_.buffer;
        outOffset = chosen;
        outPtr = stagingRing_.mapped + chosen;
        return true;
      }
    }
    // Overflow (e.g. >8 MiB burst in one frame): allocate a one-off staging buffer and retire on fence.
    // World loads can queue hundreds of textures between frames; drain before hitting memory or allocation limits.
    if (pendingOverflowStaging_.size() >= kMaxOverflowBuffers || pendingOverflowBytes_ + bytes > kMaxOverflowBytes) {
      if (!flushPendingUploadsOneShot()) return false;
    }
    BufferResource overflow{};
    if (!createHostVisibleBuffer(bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, 0, true, nullptr, overflow))
      return false;
    outBuffer = overflow.buffer;
    outOffset = 0;
    outPtr = overflow.mapped;
    pendingOverflowStaging_.push_back(overflow);
    pendingOverflowBytes_ += bytes;
    return true;
  }

  void cancelPendingImageOps(VkImage image) {
    if (image == VK_NULL_HANDLE || pendingImageOps_.empty()) return;
    pendingImageOps_.erase(
        std::remove_if(pendingImageOps_.begin(), pendingImageOps_.end(),
                       [image](const PendingImageOp &op) { return op.image == image; }),
        pendingImageOps_.end());
  }

  void transitionImageRaw(VkCommandBuffer cmd, VkImage image, VkFormat format, uint32_t numLayers,
                          VkImageLayout from, VkImageLayout to, uint32_t mip, uint32_t count) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {aspects(format), mip, count, 0, numLayers};
    VkPipelineStageFlags srcStages, dstStages;
    layoutScope(from, true, srcStages, b.srcAccessMask);
    layoutScope(to, false, dstStages, b.dstAccessMask);
    if (from == VK_IMAGE_LAYOUT_UNDEFINED) b.srcAccessMask = 0;
    vk_.cmdPipelineBarrier(cmd, srcStages, dstStages, 0, 0, nullptr, 0, nullptr, 1, &b);
  }

  void recordPendingImageOp(VkCommandBuffer cmd, const PendingImageOp &op) {
    if (op.kind == PendingImageOp::Kind::InitLayout) {
      transitionImageRaw(cmd, op.image, op.format, op.numLayers, VK_IMAGE_LAYOUT_UNDEFINED,
                         op.targetLayout, 0, VK_REMAINING_MIP_LEVELS);
    } else if (op.kind == PendingImageOp::Kind::Copy) {
      transitionImageRaw(cmd, op.image, op.format, op.numLayers, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, op.mip, 1);
      VkBufferImageCopy region{};
      region.bufferOffset = op.srcOffset;
      region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, op.mip, op.layer, op.volume ? 1u : op.slices};
      region.imageOffset = {op.x, op.y, op.z};
      region.imageExtent = {op.w, op.h, op.volume ? op.slices : 1u};
      vk_.cmdCopyBufferToImage(cmd, op.srcBuffer, op.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
      transitionImageRaw(cmd, op.image, op.format, op.numLayers, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                         VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, op.mip, 1);
    } else if (op.kind == PendingImageOp::Kind::GenMips) {
      for (unsigned i = 1; i < op.numMips; ++i) {
        if (op.mipMask & (1u << i)) continue;
        VkImageBlit b{};
        b.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, i - 1, op.layer, op.slices};
        b.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, i, op.layer, op.slices};
        b.srcOffsets[1] = {int(mipSize(op.width, i - 1)), int(mipSize(op.height, i - 1)), int(mipSize(op.depth, i - 1))};
        b.dstOffsets[1] = {int(mipSize(op.width, i)), int(mipSize(op.height, i)), int(mipSize(op.depth, i))};
        transitionImageRaw(cmd, op.image, op.format, op.numLayers, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                           VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, i - 1, 1);
        transitionImageRaw(cmd, op.image, op.format, op.numLayers, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, i, 1);
        vk_.cmdBlitImage(cmd, op.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, op.image,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, op.filter);
        transitionImageRaw(cmd, op.image, op.format, op.numLayers, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, i - 1, 1);
        transitionImageRaw(cmd, op.image, op.format, op.numLayers, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, i, 1);
      }
    }
  }

  void flushPendingUploads(VkCommandBuffer cmd, uint64_t serial) {
    if (!pendingImageOps_.empty()) {
      for (const auto &op : pendingImageOps_) recordPendingImageOp(cmd, op);
      pendingImageOps_.clear();
    }
    recordBufferCopies(cmd);
    for (auto &s : stagingSlices_)
      if (s.serial == 0) s.serial = serial;
    for (const auto &ov : pendingOverflowStaging_) {
      RetiredItem item{};
      item.serial = serial;
      item.buffer = ov;
      retiredItems_.push_back(item);
    }
    pendingOverflowStaging_.clear();
    pendingOverflowBytes_ = 0;
  }

  bool flushPendingUploadsOneShot() {
    if (pendingImageOps_.empty() && pendingOverflowStaging_.empty() && pendingBufferCopies_.empty()) return true;
    const bool ok = runOneShotCommand([&](VkCommandBuffer cmd) {
      for (const auto &op : pendingImageOps_) recordPendingImageOp(cmd, op);
      recordBufferCopies(cmd);
    });
    pendingImageOps_.clear();
    if (!pendingBufferCopies_.empty()) {  // recording never started
      pendingBufferCopies_.clear();
      ++bufferCopyEpoch_;
    }
    // The queue is idle, so every submitted frame (and any queued copy) has completed.
    if (ok) completedSerial_ = std::max(completedSerial_, nextSerial_ - 1);
    for (auto &s : stagingSlices_)
      if (s.serial == 0) s.serial = completedSerial_;
    reclaimStaging(completedSerial_);
    for (const auto &ov : pendingOverflowStaging_) freeBuffer(ov);
    pendingOverflowStaging_.clear();
    pendingOverflowBytes_ = 0;
    if (!ok) return fail("pending upload flush failed");
    return true;
  }

  bool createTextureImage(TextureResource &tex, const uint8_t *initialData, uint32_t initialSize,
                          VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT) {
    VkImageCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    const auto maximum = tex.cube        ? limits_.maxImageDimensionCube
                         : tex.depth > 1 ? limits_.maxImageDimension3D
                                         : limits_.maxImageDimension2D;
    if (tex.format == VK_FORMAT_UNDEFINED || !tex.numMips ||
        std::max({tex.width, tex.height, tex.depth}) > maximum || tex.numLayers > limits_.maxImageArrayLayers ||
        tex.numMips > 16 || (1u << (tex.numMips - 1)) > std::max({tex.width, tex.height, tex.depth}) ||
        (tex.cube && (tex.width != tex.height || (tex.numLayers > 6 && !cubeArrays_))) ||
        (tex.depth > 1 && tex.numLayers != 1))
      return false;
    ici.imageType = tex.depth > 1 ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    ici.flags = tex.cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
    ici.format = tex.format;
    ici.extent = {tex.width, tex.height, tex.depth};
    ici.mipLevels = tex.numMips;
    ici.arrayLayers = tex.numLayers;
    ici.samples = samples;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = samples != VK_SAMPLE_COUNT_1_BIT
                    ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT
                    : (VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    // STORAGE usage disables AFBC/compression on Mali, so only compute-write textures (bgfx
    // BGFX_TEXTURE_COMPUTE_WRITE = 0x100000) get it; bgfx only allows setImage on those.
    tex.storage = samples == VK_SAMPLE_COUNT_1_BIT && !tex.decode && !tex.isDepth && (tex.flags & 0x100000) &&
                  (tex.features & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT);
    if (tex.storage) ici.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    tex.attachment =
        samples != VK_SAMPLE_COUNT_1_BIT || (tex.features & (VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
                                                             VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT));
    if (samples == VK_SAMPLE_COUNT_1_BIT && tex.attachment && tex.depth == 1)
      ici.usage |=
          tex.isDepth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    VkImageFormatProperties supported{};
    auto usable = [&] {
      return vk_.imageProperties(physicalDevice_, ici.format, ici.imageType, ici.tiling, ici.usage, ici.flags,
                                 &supported) == VK_SUCCESS &&
             (supported.sampleCounts & samples) && ici.mipLevels <= supported.maxMipLevels &&
             ici.arrayLayers <= supported.maxArrayLayers && tex.width <= supported.maxExtent.width &&
             tex.height <= supported.maxExtent.height && tex.depth <= supported.maxExtent.depth;
    };
    if (!usable()) {
      // Some mobile drivers disallow storage on otherwise sampleable image types.
      if (!tex.storage || (tex.flags & 0x100000)) return false;
      tex.storage = false;
      ici.usage &= ~VK_IMAGE_USAGE_STORAGE_BIT;
      if (!usable()) return false;
    }
    if (vk_.createImage(device_, &ici, nullptr, &tex.image) != VK_SUCCESS) {
      return false;
    }

    VkMemoryRequirements mr{};
    vk_.getImageMemoryRequirements(device_, tex.image, &mr);
    uint32_t memType = findMemoryType(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (memType == UINT32_MAX) memType = findMemoryType(mr.memoryTypeBits, 0);
    if (memType == UINT32_MAX) {
      vk_.destroyImage(device_, tex.image, nullptr);
      tex.image = VK_NULL_HANDLE;
      return false;
    }

    // bgfx's render-target bits: drivers prefer those in their own allocation.
    const bool renderTarget = samples != VK_SAMPLE_COUNT_1_BIT || tex.isDepth || (tex.flags & 0xf000);
    if (!allocateSlice(mr, memType, false, !renderTarget, tex.memory) ||
        vk_.bindImageMemory(device_, tex.image, tex.memory.memory, tex.memory.offset) != VK_SUCCESS) {
      if (tex.memory) freeSlice(tex.memory);
      vk_.destroyImage(device_, tex.image, nullptr);
      tex.memory = {};
      tex.image = VK_NULL_HANDLE;
      return false;
    }

    VkImageViewCreateInfo ivci{};
    ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    ivci.image = tex.image;
    ivci.viewType = tex.cube ? (tex.numLayers > 6 ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE)
                    : tex.depth > 1     ? VK_IMAGE_VIEW_TYPE_3D
                    : tex.numLayers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY
                                        : VK_IMAGE_VIEW_TYPE_2D;
    ivci.format = tex.format;
    if (tex.bgfxFormat == 36)
      ivci.components = {VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO,
                         VK_COMPONENT_SWIZZLE_R};
    ivci.subresourceRange.aspectMask = tex.format == VK_FORMAT_S8_UINT ? VK_IMAGE_ASPECT_STENCIL_BIT
                                       : tex.isDepth                   ? VK_IMAGE_ASPECT_DEPTH_BIT
                                                                       : VK_IMAGE_ASPECT_COLOR_BIT;
    ivci.subresourceRange.levelCount = tex.numMips;
    ivci.subresourceRange.layerCount = tex.numLayers;
    if (vk_.createImageView(device_, &ivci, nullptr, &tex.view) != VK_SUCCESS) {
      freeSlice(tex.memory);
      vk_.destroyImage(device_, tex.image, nullptr);
      tex.memory = {};
      tex.image = VK_NULL_HANDLE;
      return false;
    }

    tex.depthValid = false;
    tex.stencilValid = false;
    PendingImageOp initOp{};
    initOp.kind = PendingImageOp::Kind::InitLayout;
    initOp.image = tex.image;
    initOp.format = tex.format;
    initOp.targetLayout = samples != VK_SAMPLE_COUNT_1_BIT ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
                                                           : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    initOp.width = tex.width;
    initOp.height = tex.height;
    initOp.depth = tex.depth;
    initOp.numMips = tex.numMips;
    initOp.numLayers = tex.numLayers;
    pendingImageOps_.push_back(initOp);
    return !initialData || upload(tex, initialData, initialSize, 0, 0, 0, 0, 0, tex.width, tex.height, 1, 0);
  }

  bool upload(TextureResource &t, const uint8_t *src, size_t size, unsigned mip, unsigned layer, unsigned x,
              unsigned y, unsigned z, unsigned w, unsigned h, unsigned slices, unsigned pitch,
              bool genMips = true) {
    if (!t.image || !src || !w || !h || !slices || mip >= t.numMips || layer >= t.numLayers || t.isDepth)
      return false;
    const auto &fmt = formats[t.bgfxFormat];
    const auto mw = mipSize(t.width, mip), mh = mipSize(t.height, mip);
    const bool volume = t.depth > 1;
    if (x + w > mw || y + h > mh || !fmt.aligned(x, y, w, h, mw, mh) ||
        (volume ? z + slices > mipSize(t.depth, mip) : layer + slices > t.numLayers))
      return false;
    const size_t rows = fmt.rows(h), rowBytes = fmt.columns(w) * fmt.bytes;
    if (pitch == 0 || pitch == 0xffff) pitch = rowBytes;
    if (pitch < rowBytes || (rows * slices - 1) * pitch + rowBytes > size) return false;
    size_t bytes = (t.decode ? size_t(w) * h * 4 : rows * rowBytes) * slices;
    if (bytes > UINT32_MAX) return false;
    VkBuffer stagingBuf = VK_NULL_HANDLE;
    VkDeviceSize stagingOffset = 0;
    uint8_t *dst = nullptr;
    if (!allocStaging(bytes, stagingBuf, stagingOffset, dst)) return false;
    bool ok = true;
    for (unsigned slice = 0; slice < slices && ok; ++slice) {
      auto *input = src + slice * rows * pitch;
      if (!t.decode) {
        if (pitch == rowBytes) {
          std::memcpy(dst + slice * rows * rowBytes, input, rows * rowBytes);
        } else {
          for (unsigned r = 0; r < rows; ++r)
            std::memcpy(dst + (slice * rows + r) * rowBytes, input + r * pitch, rowBytes);
        }
      } else {
        std::vector<uint8_t> packed(rows * rowBytes);
        for (unsigned r = 0; r < rows; ++r)
          std::memcpy(packed.data() + r * rowBytes, input + r * pitch, rowBytes);
        auto *output = dst + size_t(slice) * w * h * 4;
        if (t.bgfxFormat == 61 || t.bgfxFormat == 35) {
          for (unsigned i = 0; i < h; ++i)
            for (unsigned j = 0; j < w; ++j) {
              if (t.bgfxFormat == 61)
                std::memcpy(output, &packed[i * rowBytes + j * 3], 3);
              else
                std::memset(output, (packed[i * rowBytes + j / 8] & (128u >> (j % 8))) ? 255 : 0, 3);
              output[3] = 255;
              output += 4;
            }
        } else {
          // bimg decodes whole blocks, including the edge of a non-block-sized mip.
          unsigned pw = fmt.columns(w) * fmt.bw, ph = rows * fmt.bh;
          std::vector<uint8_t> rgba(size_t(pw) * ph * 4);
          ok = caps_.decodeRgba && caps_.decodeRgba(caps_.decoderContext, t.bgfxFormat, packed.data(),
                                                    packed.size(), pw, ph, rgba.data());
          if (ok)
            for (unsigned r = 0; r < h; ++r)
              std::memcpy(output + size_t(r) * w * 4, rgba.data() + size_t(r) * pw * 4, w * 4);
        }
      }
    }
    if (ok) {
      PendingImageOp copyOp{};
      copyOp.kind = PendingImageOp::Kind::Copy;
      copyOp.image = t.image;
      copyOp.format = t.format;
      copyOp.width = t.width;
      copyOp.height = t.height;
      copyOp.depth = t.depth;
      copyOp.numMips = t.numMips;
      copyOp.numLayers = t.numLayers;
      copyOp.srcBuffer = stagingBuf;
      copyOp.srcOffset = stagingOffset;
      copyOp.mip = mip;
      copyOp.layer = layer;
      copyOp.slices = slices;
      copyOp.x = static_cast<int32_t>(x);
      copyOp.y = static_cast<int32_t>(y);
      copyOp.z = static_cast<int32_t>(z);
      copyOp.w = w;
      copyOp.h = h;
      copyOp.volume = volume;
      pendingImageOps_.push_back(copyOp);
      ++drawStats_.stagingUploads;
      t.lastUse = nextSerial_;
      t.mipMask |= 1u << mip;
      if (genMips && mip == 0) fillMissingMips(t, volume ? 0 : layer, volume ? 1 : slices);
    }
    return ok;
  }

  // Atlases are created with a full chain but only mip 0 is ever uploaded; minified samples would read
  // undefined levels. Blit every unwritten level down from the previous one.
  // shortcut: block-compressed formats cannot be blitted and keep the game's own mips.
  void fillMissingMips(TextureResource &t, unsigned layer, unsigned layers) {
    if (t.numMips < 2 || t.isDepth || (t.mipMask | 1u) == (1u << t.numMips) - 1) return;
    VkFormatProperties props{};
    vk_.getPhysicalDeviceFormatProperties(physicalDevice_, t.format, &props);
    const auto need = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
    if ((props.optimalTilingFeatures & need) != need) return;
    const auto filter = props.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT
                            ? VK_FILTER_LINEAR
                            : VK_FILTER_NEAREST;
    PendingImageOp mipOp{};
    mipOp.kind = PendingImageOp::Kind::GenMips;
    mipOp.image = t.image;
    mipOp.format = t.format;
    mipOp.width = t.width;
    mipOp.height = t.height;
    mipOp.depth = t.depth;
    mipOp.numMips = t.numMips;
    mipOp.numLayers = t.numLayers;
    mipOp.mipMask = t.mipMask;
    mipOp.layer = layer;
    mipOp.slices = layers;
    mipOp.filter = filter;
    pendingImageOps_.push_back(mipOp);
    t.lastUse = nextSerial_;
  }

  VkDeviceSize allocFrameUbo(FrameSync &fs, VkDeviceSize size, uint8_t **outPtr) {
    const VkDeviceSize alignedSize = (size + minUboAlign_ - 1) & ~(minUboAlign_ - 1);
    const VkDeviceSize off = (fs.uboOffset + minUboAlign_ - 1) & ~(minUboAlign_ - 1);
    if (off + alignedSize > kFrameUboCapacity || !fs.uboMapped) {
      *outPtr = nullptr;
      return 0;
    }
    fs.uboOffset = off + alignedSize;
    *outPtr = fs.uboMapped + off;
    return off;
  }

  struct ViewMatCache {
    float viewProj[16];
    float invView[16];
    float invProj[16];
    float invViewProj[16];
    float viewRect[4];
    float viewTexel[4];
    bool hasViewProj = false;
    bool hasInvView = false;
    bool hasInvProj = false;
    bool hasInvViewProj = false;

    void init(const WyvernViewPass &vp) {
      viewRect[0] = float(vp.rect[0]);
      viewRect[1] = float(vp.rect[1]);
      viewRect[2] = float(vp.rect[2]);
      viewRect[3] = float(vp.rect[3]);
      viewTexel[0] = vp.rect[2] ? 1.0f / float(vp.rect[2]) : 0.0f;
      viewTexel[1] = vp.rect[3] ? 1.0f / float(vp.rect[3]) : 0.0f;
      viewTexel[2] = 0.0f;
      viewTexel[3] = 0.0f;
      hasViewProj = hasInvView = hasInvProj = hasInvViewProj = false;
    }

    const float *getViewProj(const WyvernViewPass &vp) {
      if (!hasViewProj) {
        mulMat4(viewProj, vp.projMat, vp.viewMat);
        hasViewProj = true;
      }
      return viewProj;
    }
    const float *getInvView(const WyvernViewPass &vp) {
      if (!hasInvView) {
        invMat4(invView, vp.viewMat);
        hasInvView = true;
      }
      return invView;
    }
    const float *getInvProj(const WyvernViewPass &vp) {
      if (!hasInvProj) {
        invMat4(invProj, vp.projMat);
        hasInvProj = true;
      }
      return invProj;
    }
    const float *getInvViewProj(const WyvernViewPass &vp) {
      if (!hasInvViewProj) {
        invMat4(invViewProj, getViewProj(vp));
        hasInvViewProj = true;
      }
      return invViewProj;
    }
  };

  struct DrawMatCache {
    float modelView[16];
    float modelViewProj[16];
    float invModel[16];
    float alphaRef[4];
    bool hasModelView = false;
    bool hasModelViewProj = false;
    bool hasInvModel = false;
    bool hasAlphaRef = false;

    const float *getModelView(const WyvernViewPass &vp, const WyvernDrawCall &draw) {
      if (!hasModelView) {
        mulMat4(modelView, vp.viewMat, draw.model);
        hasModelView = true;
      }
      return modelView;
    }
    const float *getModelViewProj(const WyvernViewPass &vp, ViewMatCache &vmc, const WyvernDrawCall &draw) {
      if (!hasModelViewProj) {
        if (hasModelView) {
          mulMat4(modelViewProj, vp.projMat, modelView);
        } else {
          mulMat4(modelViewProj, vmc.getViewProj(vp), draw.model);
        }
        hasModelViewProj = true;
      }
      return modelViewProj;
    }
    const float *getInvModel(const WyvernDrawCall &draw) {
      if (!hasInvModel) {
        invMat4(invModel, draw.model);
        hasInvModel = true;
      }
      return invModel;
    }
    const float *getAlphaRef(const WyvernDrawCall &draw) {
      if (!hasAlphaRef) {
        const float ar = float((draw.stateFlags & BGFX_STATE_ALPHA_REF_MASK) >> BGFX_STATE_ALPHA_REF_SHIFT) / 255.0f;
        alphaRef[0] = alphaRef[1] = alphaRef[2] = alphaRef[3] = ar;
        hasAlphaRef = true;
      }
      return alphaRef;
    }
  };

  static void initShaderUniformMetadata(ShaderResource &sh) {
    sh.predefMask = 0;
    sh.uniformResolveVersion = 0;
    sh.resolvedMembers.clear();
    sh.resolvedDecls.clear();
    unsigned size = 0;
    for (const auto &u : sh.uniforms) {
      if (!u.isSampler() && !u.isStorage()) {
        size += std::max<unsigned>(1, u.num) * (u.baseType() == bgfx::UniformType::Mat4   ? 64
                                                : u.baseType() == bgfx::UniformType::Mat3 ? 48
                                                                                          : 16);
      }
    }
    sh.resolvedUboSize = std::max<unsigned>({size, 256u, sh.uniformBufferSize, sh.ublock.size});
    if (!sh.ublock.members.empty()) {
      sh.resolvedMembers.reserve(sh.ublock.members.size());
      for (const auto &m : sh.ublock.members) {
        const PredefUniform p = classifyPredefUniform(m.name);
        sh.predefMask |= predefBit(p);
        sh.resolvedMembers.push_back(ResolvedUblockMember{p, 0xffffu});
      }
    } else {
      uint32_t cursor = 0;
      for (const auto &decl : sh.uniforms) {
        if (decl.isSampler() || decl.isStorage()) continue;
        const auto bt = decl.baseType();
        const uint32_t elemSize = (bt == bgfx::UniformType::Mat4) ? 64u
                                : (bt == bgfx::UniformType::Mat3) ? 48u
                                : 16u;
        const uint16_t count = std::max<uint16_t>(1u, decl.num);
        const uint32_t bytes = elemSize * count;
        cursor = (cursor + 15u) & ~15u;
        const PredefUniform p = classifyPredefUniform(decl.name);
        sh.predefMask |= predefBit(p);
        sh.resolvedDecls.push_back(ResolvedDecl{p, 0xffffu, cursor, bytes, count, bt});
        cursor += bytes;
      }
    }
  }

  uint16_t findUniformHandleByName(const std::string &name) const {
    auto git = uniformNameToGroup_.find(name);
    if (git == uniformNameToGroup_.end()) return 0xffffu;
    return uniformGroupActive_[git->second];
  }

  void ensureUniformHandlesResolved(ShaderResource &sh) {
    if (sh.uniformResolveVersion == uniformTableVersion_) return;
    sh.nonPredefUniformHandles.clear();
    sh.fastPackOps.clear();
    auto srcElemFloats = [](bgfx::UniformType::Enum t) {
      return t == bgfx::UniformType::Mat4 ? 16u : t == bgfx::UniformType::Mat3 ? 9u
           : t == bgfx::UniformType::Vec4 ? 4u : 1u;
    };
    if (!sh.ublock.members.empty()) {
      sh.fastPackOps.reserve(sh.ublock.members.size());
      const uint32_t cap = sh.resolvedUboSize;
      for (size_t i = 0; i < sh.ublock.members.size(); ++i) {
        const auto &m = sh.ublock.members[i];
        const PredefUniform predef = sh.resolvedMembers[i].predef;
        uint16_t uh = 0xffffu;
        unsigned elem = 4u, srcRows = 4u;
        if (predef != PredefUniform::None) {
          const bool isVec4 = (predef == PredefUniform::ViewRect ||
                               predef == PredefUniform::ViewTexel ||
                               predef == PredefUniform::AlphaRef4);
          elem = isVec4 ? 4u : 16u;
          srcRows = 4u;
        } else {
          uh = findUniformHandleByName(m.name);
          sh.resolvedMembers[i].uniformHandle = uh;
          if (uh == 0xffffu) {
            if (unresolvedUniforms_.insert(m.name).second)
              logInfo("uniform member unresolved (zero-filled): " + m.name);
            continue;
          }
          sh.nonPredefUniformHandles.push_back(uh);
          auto uit = uniforms_.find(uh);
          if (uit != uniforms_.end()) {
            elem = srcElemFloats(uit->second.type);
            srcRows = uit->second.type == bgfx::UniformType::Mat3 ? 3u : 4u;
          }
        }
        if (m.offset >= cap) continue;
        const uint32_t availBytes = (cap - m.offset) & ~3u;
        FastPackOp op{};
        op.dstOffset = m.offset;
        op.uniformHandle = uh;
        op.memberIdx = static_cast<uint16_t>(i);
        op.predef = predef;
        op.kind = 1;
        if (!m.cols) {
          const unsigned rows = std::min(m.rows, elem);
          const uint32_t stride = m.arrayStride ? m.arrayStride : m.rows * 4u;
          if (rows && (m.arrayLen == 1 || (stride == elem * 4u && rows == elem))) {
            op.kind = 0;
            op.maxBytes = std::min<uint32_t>(m.arrayLen * rows * 4u, availBytes);
          }
        } else if (!m.rowMajor) {
          const unsigned effElem = std::max(elem, m.cols * srcRows);
          const unsigned copyRows = std::min(m.rows, srcRows);
          const uint32_t stride = m.arrayStride ? m.arrayStride : m.cols * m.matStride;
          if (copyRows && copyRows == srcRows && m.matStride == srcRows * 4u &&
              (m.arrayLen == 1 || (stride == effElem * 4u && m.cols * srcRows == effElem))) {
            op.kind = 0;
            op.maxBytes = std::min<uint32_t>(m.arrayLen * m.cols * copyRows * 4u, availBytes);
          }
        }
        sh.fastPackOps.push_back(op);
      }
    } else {
      size_t di = 0;
      for (const auto &decl : sh.uniforms) {
        if (decl.isSampler() || decl.isStorage()) continue;
        if (di < sh.resolvedDecls.size() && sh.resolvedDecls[di].predef == PredefUniform::None) {
          const uint16_t h = findUniformHandleByName(decl.name);
          sh.resolvedDecls[di].uniformHandle = h;
          if (h != 0xffffu) sh.nonPredefUniformHandles.push_back(h);
        }
        ++di;
      }
    }
    sh.uniformResolveVersion = uniformTableVersion_;
  }

  void ensureSamplerHandlesResolved(ProgramResource &prog) {
    if (prog.samplerResolveVersion == uniformTableVersion_) return;
    prog.samplerUniformHandles.resize(prog.bindings.size(), 0xffffu);
    for (size_t i = 0; i < prog.bindings.size(); ++i) {
      const auto &name = prog.bindings[i].samplerName;
      if (name.empty()) {
        prog.samplerUniformHandles[i] = 0xffffu;
        continue;
      }
      prog.samplerUniformHandles[i] = findUniformHandleByName(name);
    }
    prog.samplerResolveVersion = uniformTableVersion_;
  }

  static const float *resolvePredefPtr(PredefUniform p, const WyvernViewPass &vp, ViewMatCache &vmc,
                                       const WyvernDrawCall &draw, DrawMatCache &dmc, unsigned &outFloats) {
    switch (p) {
      case PredefUniform::ModelViewProj: outFloats = 16; return dmc.getModelViewProj(vp, vmc, draw);
      case PredefUniform::ModelView:     outFloats = 16; return dmc.getModelView(vp, draw);
      case PredefUniform::ViewProj:      outFloats = 16; return vmc.getViewProj(vp);
      case PredefUniform::View:          outFloats = 16; return vp.viewMat;
      case PredefUniform::Proj:          outFloats = 16; return vp.projMat;
      case PredefUniform::Model:         outFloats = 16; return draw.model;
      case PredefUniform::InvView:       outFloats = 16; return vmc.getInvView(vp);
      case PredefUniform::InvProj:       outFloats = 16; return vmc.getInvProj(vp);
      case PredefUniform::InvViewProj:   outFloats = 16; return vmc.getInvViewProj(vp);
      case PredefUniform::InvModel:      outFloats = 16; return dmc.getInvModel(draw);
      case PredefUniform::ViewRect:      outFloats = 4;  return vmc.viewRect;
      case PredefUniform::ViewTexel:     outFloats = 4;  return vmc.viewTexel;
      case PredefUniform::AlphaRef4:     outFloats = 4;  return dmc.getAlphaRef(draw);
      case PredefUniform::None:
      default:                           outFloats = 0;  return nullptr;
    }
  }

  void packShaderUniforms(ShaderResource &sh,
                          const WyvernViewPass &vp,
                          ViewMatCache &vmc,
                          const WyvernDrawCall &draw,
                          DrawMatCache &dmc,
                          uint8_t *dst,
                          uint32_t dstCap) {
    ensureUniformHandlesResolved(sh);
    auto srcElemFloats = [](bgfx::UniformType::Enum t) {
      return t == bgfx::UniformType::Mat4 ? 16u : t == bgfx::UniformType::Mat3 ? 9u
           : t == bgfx::UniformType::Vec4 ? 4u : 1u;
    };

    if (!sh.ublock.members.empty()) {
      for (const auto &op : sh.fastPackOps) {
        if (op.kind == 0) {
          if (op.predef != PredefUniform::None) {
            unsigned pf = 0;
            const float *src = resolvePredefPtr(op.predef, vp, vmc, draw, dmc, pf);
            const uint32_t bytes = std::min<uint32_t>(pf * 4u, op.maxBytes);
            if (bytes && op.dstOffset + bytes <= dstCap) std::memcpy(dst + op.dstOffset, src, bytes);
          } else {
            auto uit = uniforms_.find(op.uniformHandle);
            if (uit != uniforms_.end() && !uit->second.data.empty()) {
              const size_t avail = uit->second.data.size() & ~size_t(3);
              const size_t bytes = std::min<size_t>(op.maxBytes, avail);
              if (bytes && op.dstOffset + bytes <= dstCap) std::memcpy(dst + op.dstOffset, uit->second.data.data(), bytes);
            }
          }
          continue;
        }
        const auto &m = sh.ublock.members[op.memberIdx];
        const float *src = nullptr;
        size_t srcFloats = 0;
        unsigned elem = 4, rows = 4;
        if (op.predef != PredefUniform::None) {
          unsigned pf = 0;
          src = resolvePredefPtr(op.predef, vp, vmc, draw, dmc, pf);
          srcFloats = pf;
          elem = pf;
          rows = 4;
        } else {
          auto uit = uniforms_.find(op.uniformHandle);
          if (uit == uniforms_.end() || uit->second.data.empty()) continue;
          const auto &u = uit->second;
          src = reinterpret_cast<const float *>(u.data.data());
          srcFloats = u.data.size() / 4;
          elem = srcElemFloats(u.type);
          rows = u.type == bgfx::UniformType::Mat3 ? 3 : 4;
        }
        packUniformMember(m, src, srcFloats, elem, rows, dst, dstCap);
      }
      return;
    }

    for (const auto &rd : sh.resolvedDecls) {
      if (rd.offset + rd.bytes > dstCap) break;
      if (rd.predef != PredefUniform::None) {
        unsigned pf = 0;
        const float *src = resolvePredefPtr(rd.predef, vp, vmc, draw, dmc, pf);
        std::memcpy(dst + rd.offset, src, std::min<uint32_t>(pf * 4u, rd.bytes));
      } else if (rd.uniformHandle != 0xffffu) {
        auto uit = uniforms_.find(rd.uniformHandle);
        if (uit != uniforms_.end() && !uit->second.data.empty()) {
          const auto &data = uit->second.data;
          if (rd.baseType == bgfx::UniformType::Mat3) {
            for (unsigned col = 0; col < rd.count * 3u && (col + 1) * 12 <= data.size(); ++col)
              std::memcpy(dst + rd.offset + col * 16, data.data() + col * 12, 12);
          } else {
            std::memcpy(dst + rd.offset, data.data(), std::min<size_t>(rd.bytes, data.size()));
          }
        }
      }
    }
  }

  VkPipeline getOrCreatePipeline(const WyvernDrawCall &draw, const ProgramResource &prog,
                                 const ShaderResource &vsh, const ShaderResource &fsh,
                                 const std::array<const WyvernRdVertexLayout *, 4> &layouts,
                                 const Target &target) {
    PipelineKey key{};
    key.program = draw.program;
    for (unsigned i = 0; i < 4; ++i)
      if (layouts[i]) key.layoutHash[i] = layouts[i]->hash;
    key.layoutHash[4] = draw.instanceStride | (unsigned(draw.streamMask) << 16);
    // Mask state bits that affect graphics pipeline state (ignore alpha-ref / dynamic bits).
    key.stateFlags = draw.stateFlags & (BGFX_STATE_WRITE_MASK | BGFX_STATE_DEPTH_TEST_MASK |
                                        BGFX_STATE_BLEND_MASK | BGFX_STATE_BLEND_EQUATION_MASK |
                                        BGFX_STATE_CULL_MASK | BGFX_STATE_PT_MASK);
    key.stateFlags |= draw.stateFlags & (BGFX_STATE_BLEND_INDEPENDENT |
                                         BGFX_STATE_BLEND_ALPHA_TO_COVERAGE);
    if (draw.stateFlags & BGFX_STATE_BLEND_INDEPENDENT) key.independent = draw.rgba;
    key.stencil = draw.stencil;
    key.renderPass = target.pass;
    const uint32_t rot = static_cast<uint32_t>(target.rotation);
    key.rotation = static_cast<uint8_t>(rot);
    if (fsh.usesFragCoord && !target.bottomLeft) {
      if (rot == 0u || rot == 3u) key.fragHeight = target.logicalExtent.height;
      if (rot == 2u || rot == 3u) key.fragWidth = target.logicalExtent.width;
    } else if (fsh.usesDerivatives && !target.bottomLeft && rot == 0u) {
      key.fragHeight = 1u;
    }

    if (lastPipeValid_ && key == lastPipeKey_) {
      return lastPipe_;
    }

    const size_t baseSlot = size_t(draw.program) * 2u;
    if (baseSlot + 1u < fastPipeByProgram_.size()) {
      const auto &s0 = fastPipeByProgram_[baseSlot];
      if (s0.valid && s0.key == key) {
        lastPipeKey_ = key;
        lastPipe_ = s0.pipe;
        lastPipeValid_ = true;
        return s0.pipe;
      }
      const auto &s1 = fastPipeByProgram_[baseSlot + 1u];
      if (s1.valid && s1.key == key) {
        lastPipeKey_ = key;
        lastPipe_ = s1.pipe;
        lastPipeValid_ = true;
        return s1.pipe;
      }
    }

    auto recordFastPipe = [&](VkPipeline pipe) {
      if (baseSlot + 1u >= fastPipeByProgram_.size()) {
        fastPipeByProgram_.resize(baseSlot + 2u);
      }
      fastPipeByProgram_[baseSlot + 1u] = fastPipeByProgram_[baseSlot];
      fastPipeByProgram_[baseSlot] = FastPipeSlot{key, pipe, true};
      lastPipeKey_ = key;
      lastPipe_ = pipe;
      lastPipeValid_ = true;
    };

    auto it = pipelines_.find(key);
    if (it != pipelines_.end()) {
      recordFastPipe(it->second);
      return it->second;
    }

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = prog.linkedVertex ? prog.linkedVertex : vsh.module;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fsh.module;
    stages[1].pName = "main";
    const uint32_t vsRot = rot;
    const VkSpecializationMapEntry vsEntry{0, 0, sizeof(vsRot)};
    const VkSpecializationInfo vsSpec{1, &vsEntry, sizeof(vsRot), &vsRot};
    if (vsh.translated && vsRot != 0u) stages[0].pSpecializationInfo = &vsSpec;
    struct FragSpecData {
      float height;
      float width;
      uint32_t rotation;
    } fsSpecData{float(key.fragHeight), float(key.fragWidth), rot};
    const VkSpecializationMapEntry fsEntries[3] = {
        {0, offsetof(FragSpecData, height), sizeof(fsSpecData.height)},
        {1, offsetof(FragSpecData, width), sizeof(fsSpecData.width)},
        {2, offsetof(FragSpecData, rotation), sizeof(fsSpecData.rotation)},
    };
    const VkSpecializationInfo fsSpec{3, fsEntries, sizeof(fsSpecData), &fsSpecData};
    if (fsh.usesFragCoord || fsh.usesDerivatives) stages[1].pSpecializationInfo = &fsSpec;

    std::vector<VkVertexInputBindingDescription> bindings;
    std::vector<VkVertexInputAttributeDescription> attribs;
    for (unsigned i = 0; i < 4; ++i)
      if (layouts[i]) bindings.push_back({i, layouts[i]->stride, VK_VERTEX_INPUT_RATE_VERTEX});
    if (draw.instanceStride) bindings.push_back({4, draw.instanceStride, VK_VERTEX_INPUT_RATE_INSTANCE});
    std::string inputsDesc;
    auto failWith = [&](std::string why) -> VkPipeline {
      pipelineWhy_ = why + " inputs=[" + inputsDesc + "]";
      return VK_NULL_HANDLE;
    };
    std::unordered_map<unsigned, bool> scaledInputs;
    bool needZero = false;
    for (auto input : vsh.inputs) {
      char buf[64];
      std::snprintf(buf, sizeof(buf), "%s%u:sem%u", inputsDesc.empty() ? "" : " ", input.location, input.semantic);
      inputsDesc += buf;
      if (input.location >= limits_.maxVertexInputAttributes) return failWith("input location over device limit");
      unsigned loc = input.semantic;
      if (loc >= 24) return failWith("unknown vertex semantic");
      if (loc >= 19) {
        // RenderDragon may omit the instance stream that a shader declares; GL then reads constant zero.
        if (draw.instanceStride >= (loc - 18) * 16) {
          attribs.push_back({input.location, 4, VK_FORMAT_R32G32B32A32_SFLOAT, (loc - 19) * 16});
          inputsDesc += "->inst";
        } else {
          attribs.push_back({input.location, 5, VK_FORMAT_R32G32B32A32_SFLOAT, 0});
          needZero = true;
          inputsDesc += "->zero";
        }
        continue;
      }
      unsigned i = 0;
      while (i < 4 && (!layouts[i] || layouts[i]->attributes[loc] == 0xffff))
        ++i;
      if (i == 4) {
        // Material shaders declare attributes that some vertex layouts lack. GL supplies a constant
        // attribute; Vulkan requires every consumed location to be described.
        attribs.push_back({input.location, 5, VK_FORMAT_R32G32B32A32_SFLOAT, 0});
        needZero = true;
        inputsDesc += "->zero";
        continue;
      }
      const auto &l = *layouts[i];
      uint16_t raw = l.attributes[loc];
      auto format = rdAttribToVkFormat((raw >> 3) & 7, (raw & 3) + 1, (raw & 0x80) != 0);
      std::snprintf(buf, sizeof(buf), "->b%u/fmt%d/off%u/stride%u", i, int(format), l.offset[loc], l.stride);
      inputsDesc += buf;
      if (l.offset[loc] >= l.stride || l.offset[loc] > limits_.maxVertexInputAttributeOffset)
        return failWith("attribute offset outside stride or device limit");
      // Integer shader inputs (e.g. the Play UI) always fetch integers. For
      // float inputs emulate missing *SCALED formats via a numeric shader
      // conversion. In these Vulkan format families *INT follows *SCALED by 2.
      if (isScaledFormat(format) && (input.integer || !vertexFormatSupported(format))) {
        format = VkFormat(int(format) + 2);
        const unsigned type = (raw >> 3) & 7;
        if (!input.integer) scaledInputs[input.variable] = type == 1 || type == 4;
      }
      if (!vertexFormatSupported(format)) return failWith("vertex format unsupported by device");
      attribs.push_back({input.location, i, format, l.offset[loc]});
    }
    if (needZero) {
      if (!zeroVertex_.buffer) return failWith("default attribute buffer unavailable");
      bindings.push_back({5, 0, VK_VERTEX_INPUT_RATE_VERTEX});
    }
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vi.vertexBindingDescriptionCount = bindings.size();
    vi.pVertexBindingDescriptions = bindings.data();
    vi.vertexAttributeDescriptionCount = attribs.size();
    vi.pVertexAttributeDescriptions = attribs.data();

    VkPipelineInputAssemblyStateCreateInfo ia{};
    ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    const uint64_t pt = draw.stateFlags & BGFX_STATE_PT_MASK;
    if (pt == BGFX_STATE_PT_TRISTRIP) ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    else if (pt == BGFX_STATE_PT_LINES) ia.topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
    else if (pt == BGFX_STATE_PT_LINESTRIP) ia.topology = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
    else if (pt == BGFX_STATE_PT_POINTS) ia.topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
    else ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    VkPipelineViewportStateCreateInfo vp{};
    vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vp.viewportCount = 1;
    vp.scissorCount = 1;

    VkPipelineRasterizationStateCreateInfo rs{};
    rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    const uint64_t cull = draw.stateFlags & BGFX_STATE_CULL_MASK;
    // Both GLES submits set GL_CW once. Bit 37 culls BACK, bit 36 FRONT
    // (70.3 +135cca68, 71.1 +135f2d88). Negative viewport preserves GL winding.
    rs.frontFace = target.bottomLeft ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    if (cull & BGFX_STATE_CULL_CCW) rs.cullMode = VK_CULL_MODE_BACK_BIT;
    else if (cull & BGFX_STATE_CULL_CW) rs.cullMode = VK_CULL_MODE_FRONT_BIT;
    rs.depthBiasEnable = VK_TRUE;
    rs.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo ms{};
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = target.samples;
    ms.alphaToCoverageEnable = (draw.stateFlags & BGFX_STATE_BLEND_ALPHA_TO_COVERAGE) != 0;

    VkPipelineDepthStencilStateCreateInfo ds{};
    ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    // GLES uses GL_ALWAYS for write-only depth (70.3 +135ccb00).
    const bool hasDepthTest = (draw.stateFlags & (BGFX_STATE_DEPTH_TEST_MASK | BGFX_STATE_WRITE_Z)) != 0;
    ds.depthTestEnable = (target.depth && hasDepthTest) ? VK_TRUE : VK_FALSE;
    ds.depthWriteEnable = (target.depth && (draw.stateFlags & BGFX_STATE_WRITE_Z) != 0) ? VK_TRUE : VK_FALSE;
    ds.depthCompareOp = bgfxDepthTestToVk(draw.stateFlags);
    if (draw.stencil && (aspects(target.depth) & VK_IMAGE_ASPECT_STENCIL_BIT)) {
      ds.stencilTestEnable = VK_TRUE;
      ds.front = stencilState(uint32_t(draw.stencil));
      ds.back = draw.stencil >> 32 ? stencilState(draw.stencil >> 32) : ds.front;
      // Old Mali drivers break discard + stencil with depth testing off; an always-passing test avoids it.
      if (quirks_.stencilDiscardBug && !ds.depthTestEnable) {
        ds.depthTestEnable = VK_TRUE;
        ds.depthCompareOp = VK_COMPARE_OP_ALWAYS;
#ifndef __ANDROID__
        ++renderPassAudit.stencilDiscardWorkarounds;
#endif
      }
    }

    VkPipelineColorBlendAttachmentState cba{};
    cba.colorWriteMask = 0;
    if (draw.stateFlags & BGFX_STATE_WRITE_R) cba.colorWriteMask |= VK_COLOR_COMPONENT_R_BIT;
    if (draw.stateFlags & BGFX_STATE_WRITE_G) cba.colorWriteMask |= VK_COLOR_COMPONENT_G_BIT;
    if (draw.stateFlags & BGFX_STATE_WRITE_B) cba.colorWriteMask |= VK_COLOR_COMPONENT_B_BIT;
    if (draw.stateFlags & BGFX_STATE_WRITE_A) cba.colorWriteMask |= VK_COLOR_COMPONENT_A_BIT;
    auto equation = [](unsigned n) { return n <= 4 ? VkBlendOp(n) : VK_BLEND_OP_ADD; };
    auto equations = unsigned(draw.stateFlags >> BGFX_STATE_BLEND_EQUATION_SHIFT);
    const uint64_t blendBits = (draw.stateFlags & BGFX_STATE_BLEND_MASK) >> BGFX_STATE_BLEND_SHIFT;
    if (blendBits != 0) {
      cba.blendEnable = VK_TRUE;
      cba.srcColorBlendFactor = bgfxBlendToVk(static_cast<uint32_t>((blendBits >> 0) & 0xfu));
      cba.dstColorBlendFactor = bgfxBlendToVk(static_cast<uint32_t>((blendBits >> 4) & 0xfu));
      cba.colorBlendOp = equation(equations & 7);
      cba.srcAlphaBlendFactor = bgfxBlendToVk(static_cast<uint32_t>((blendBits >> 8) & 0xfu));
      cba.dstAlphaBlendFactor = bgfxBlendToVk(static_cast<uint32_t>((blendBits >> 12) & 0xfu));
      cba.alphaBlendOp = equation((equations >> 3) & 7);
    }

    VkPipelineColorBlendStateCreateInfo cb{};
    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    std::array<VkPipelineColorBlendAttachmentState, 8> blends;
    blends.fill(cba);
    if (deviceInfo_.independentBlend && (draw.stateFlags & BGFX_STATE_BLEND_INDEPENDENT)) {
      for (unsigned i = 1; i < std::min(4u, target.colors); ++i) {
        auto &b = blends[i];
        unsigned bits = (draw.rgba >> ((i - 1) * 11)) & 0x7ff;
        b.blendEnable = bits != 0;
        b.srcColorBlendFactor = b.srcAlphaBlendFactor = bgfxBlendToVk(bits & 15);
        b.dstColorBlendFactor = b.dstAlphaBlendFactor = bgfxBlendToVk((bits >> 4) & 15);
        b.colorBlendOp = b.alphaBlendOp = equation(bits >> 8);
      }
    }
    cb.attachmentCount = target.colors;
    cb.pAttachments = blends.data();

    const VkDynamicState dynStates[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
                                        VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_DEPTH_BIAS};
    VkPipelineDynamicStateCreateInfo dyn{};
    dyn.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dyn.dynamicStateCount = std::size(dynStates);
    dyn.pDynamicStates = dynStates;

    VkGraphicsPipelineCreateInfo gpci{};
    gpci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gpci.stageCount = 2;
    gpci.pStages = stages;
    gpci.pVertexInputState = &vi;
    gpci.pInputAssemblyState = &ia;
    gpci.pViewportState = &vp;
    gpci.pRasterizationState = &rs;
    gpci.pMultisampleState = &ms;
    gpci.pDepthStencilState = &ds;
    gpci.pColorBlendState = &cb;
    gpci.pDynamicState = &dyn;
    gpci.layout = prog.layout;
    gpci.renderPass = target.pass;
    gpci.subpass = 0;

    VkShaderModule converted = VK_NULL_HANDLE;
    if (!scaledInputs.empty()) {
      std::vector<uint32_t> words;
      std::string error;
      if (prog.linkedVertex && !linkVaryings(vsh.varyings, fsh.varyings, vsh.vertexWords, words, error))
        return failWith(error);
      if (words.empty()) words = vsh.vertexWords;
      if (!convertScaledInputs(words, std::move(scaledInputs))) return failWith("unsupported scaled input");
      VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
      info.codeSize = words.size() * sizeof(uint32_t);
      info.pCode = words.data();
      if (vk_.createShaderModule(device_, &info, nullptr, &converted) != VK_SUCCESS)
        return failWith("scaled input module creation failed");
      stages[0].module = converted;
    }
    VkPipeline pipe = VK_NULL_HANDLE;
    const int64_t t0 = clockNs();
    const VkResult vr = vk_.createGraphicsPipelines(device_, pipelineCache_, 1, &gpci, nullptr, &pipe);
    drawStats_.pipeNs += clockNs() - t0;
    ++drawStats_.pipesBuilt;
    if (converted) vk_.destroyShaderModule(device_, converted, nullptr);
    if (vr != VK_SUCCESS) {
      pipelines_[key] = VK_NULL_HANDLE;  // negative cache so we don't stall every frame
      return failWith(std::string("vkCreateGraphicsPipelines=") + vkResultName(vr));
    }
    pipelines_[key] = pipe;
    ++pipelinesSinceSave_;
    recordFastPipe(pipe);
    return pipe;
  }

  bool vertexFormatSupported(VkFormat format) {
#if !defined(__ANDROID__)
    if (disableScaledVertexFormats && isScaledFormat(format)) return false;
#endif
    auto it = vertexFormatOk_.find(int(format));
    if (it != vertexFormatOk_.end()) return it->second;
    VkFormatProperties props{};
    vk_.getPhysicalDeviceFormatProperties(physicalDevice_, format, &props);
    return vertexFormatOk_[int(format)] = (props.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) != 0;
  }

  // One line per failing program with everything needed to reproduce the pipeline on a host.
  void logPipelineFailure(const WyvernDrawCall &draw, const ProgramResource &prog, const ShaderResource &vsh,
                          const ShaderResource &fsh, const std::array<const WyvernRdVertexLayout *, 4> &layouts,
                          const Target &target) {
    if (!pipelineLogged_.insert(draw.program).second) return;
    char buf[512];
    std::snprintf(buf, sizeof(buf),
                  "graphics pipeline failed (draw skipped): prog=%u vs=%u/%016llx fs=%u/%016llx linked=%d "
                  "streams=0x%x inst=%u layouts=%08x,%08x,%08x,%08x rp=%p colors=%u depthFmt=%d samples=%d "
                  "state=0x%016llx stencil=0x%016llx rgba=0x%08x fragH=%u: ",
                  draw.program, prog.vsh.idx, (unsigned long long)vsh.blobHash, prog.fsh.idx,
                  (unsigned long long)fsh.blobHash, prog.linkedVertex != VK_NULL_HANDLE, unsigned(draw.streamMask),
                  unsigned(draw.instanceStride), layouts[0] ? layouts[0]->hash : 0, layouts[1] ? layouts[1]->hash : 0,
                  layouts[2] ? layouts[2]->hash : 0, layouts[3] ? layouts[3]->hash : 0, (void *)target.pass,
                  target.colors, int(target.depth), int(target.samples), (unsigned long long)draw.stateFlags,
                  (unsigned long long)draw.stencil, unsigned(draw.rgba), target.extent.height);
    std::string msg = buf + pipelineWhy_;
#if defined(__ANDROID__)
    __android_log_print(ANDROID_LOG_ERROR, "WyvernVK", "%s", msg.c_str());
    status::setError(msg.c_str());
#else
    std::fprintf(stderr, "[WyvernVK] %s\n", msg.c_str());
#endif
  }

  VkSampler samplerFor(uint32_t flags, const TextureResource &tex) {
    flags &= 0xf07ffu;
    if (!(tex.features & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT))
      flags |= BGFX_SAMPLER_MAG_POINT | BGFX_SAMPLER_MIN_POINT | BGFX_SAMPLER_MIP_POINT;
    for (uint32_t i = 0; i < samplerFastCount_; ++i) {
      if (samplerFastKeys_[i] == flags) return samplerFastVals_[i];
    }
    auto it = samplers_.find(flags);
    if (it != samplers_.end()) {
      if (samplerFastCount_ < 8u) {
        samplerFastKeys_[samplerFastCount_] = flags;
        samplerFastVals_[samplerFastCount_] = it->second;
        ++samplerFastCount_;
      }
      return it->second;
    }
    if (samplers_.size() + 1 >= limits_.maxSamplerAllocationCount) return defaultSampler_;
    constexpr VkSamplerAddressMode wrap[] = {
        VK_SAMPLER_ADDRESS_MODE_REPEAT, VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT,
        VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER};
    VkSamplerCreateInfo info{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    info.addressModeU = wrap[flags & 3];
    info.addressModeV = wrap[(flags >> 2) & 3];
    info.addressModeW = wrap[(flags >> 4) & 3];
    info.minFilter = (flags & BGFX_SAMPLER_MIN_POINT) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    info.magFilter = (flags & BGFX_SAMPLER_MAG_POINT) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    info.mipmapMode =
        (flags & BGFX_SAMPLER_MIP_POINT) ? VK_SAMPLER_MIPMAP_MODE_NEAREST : VK_SAMPLER_MIPMAP_MODE_LINEAR;
    info.compareEnable = (flags & BGFX_SAMPLER_COMPARE_MASK) != 0;
    info.compareOp = bgfxDepthTestToVk((flags >> 16) << BGFX_STATE_DEPTH_TEST_SHIFT);
    info.maxLod = VK_LOD_CLAMP_NONE;
    VkSampler sampler{};
    if (vk_.createSampler(device_, &info, nullptr, &sampler) != VK_SUCCESS) return VK_NULL_HANDLE;
    if (samplerFastCount_ < 8u) {
      samplerFastKeys_[samplerFastCount_] = flags;
      samplerFastVals_[samplerFastCount_] = sampler;
      ++samplerFastCount_;
    }
    return samplers_[flags] = sampler;
  }

  const OffscreenFbResource *activeTarget_ = nullptr;  // offscreen target of the draw being recorded

  bool bindResources(FrameSync &fs, const WyvernViewPass &view, ViewMatCache &vmc,
                     const WyvernDrawCall &draw, ProgramResource &program,
                     ShaderResource *vsh, ShaderResource *fsh, CmdStateCache *cmdState) {
    if (program.bindings.empty()) return true;
    ensureSamplerHandlesResolved(program);
    const auto count = program.bindings.size();

    DrawMatCache dmc;
    const bool cacheable = (count <= kDescCacheMaxBindings);
    uint64_t probeA[kDescCacheMaxBindings];
    uint64_t probeB[kDescCacheMaxBindings];
    uint64_t keyHash = 14695981039346656037ULL ^ draw.program;
    keyHash *= 1099511628211ULL;

    uint32_t dynOffsets[kMaxDynamicUbosPerProgram];
    uint32_t dynCount = 0;

    const WyvernDrawBinding *texByStage[16];
    uint32_t texStageMask = 0;
    uint32_t anyStageMask = 0;
    bool hasHighOrNonTex = false;
    bool hasSepSampler = false;
    if (program.hasNonUboBindings) {
      for (unsigned j = 0; j < draw.numBindings; ++j) {
        const auto &b = draw.bindings[j];
        if (b.stage < 32u) anyStageMask |= (1u << b.stage);
        else hasHighOrNonTex = true;
        if (b.type == 3 && b.stage < 16u) {
          if (!(texStageMask & (1u << b.stage))) {
            texByStage[b.stage] = &b;
            texStageMask |= (1u << b.stage);
          }
        } else if (b.type == 9) {
          hasSepSampler = true;
        } else {
          hasHighOrNonTex = true;
        }
      }
    }

    // Only populate descriptor write arrays when non-cacheable (or later on cache miss).
    if (!cacheable) {
      descriptorImages_.resize(count);
      descriptorBuffers_.resize(count);
      descriptorWrites_.assign(count, VkWriteDescriptorSet{});
    }

    for (size_t i = 0; i < count; ++i) {
      const auto &d = program.bindings[i];
      const VkDescriptorType dtype = d.layout.descriptorType;
      uint64_t ka = 0, kb = 0;
      if (dtype == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) {
        if (dynCount >= kMaxDynamicUbosPerProgram) return false;
        ShaderResource &sh = (d.layout.stageFlags == VK_SHADER_STAGE_FRAGMENT_BIT)
                                 ? (fsh ? *fsh : shaders_.at(program.fsh.idx))
                                 : (vsh ? *vsh : shaders_.at(program.vsh.idx));
        const unsigned size = sh.resolvedUboSize;
        if (size > limits_.maxUniformBufferRange) return false;
        ensureUniformHandlesResolved(sh);
        VkDeviceSize offset = 0;
        bool reused = false;
        if ((sh.predefMask & kDrawPredefMask) == 0 &&
            sh.lastUboFrameIdx == frameIndex_ &&
            sh.lastUboFrameGen == fs.frameGen &&
            sh.lastUboUniformVer == uniformTableVersion_ &&
            ((sh.predefMask & kViewPredefMask) == 0 || sh.lastUboViewSeq == currentViewSeq_)) {
          if (sh.lastUboWriteSeq == uniformWriteSeq_) {
            reused = true;
          } else {
            reused = true;
            for (uint16_t uh : sh.nonPredefUniformHandles) {
              auto uit = uniforms_.find(uh);
              if (uit != uniforms_.end() && uit->second.writeSeq > sh.lastUboWriteSeq) {
                reused = false;
                break;
              }
            }
          }
          if (reused) offset = sh.lastUboOffset;
        }
        if (!reused) {
          uint8_t *mapped = nullptr;
          offset = allocFrameUbo(fs, size, &mapped);
          if (!mapped) return false;
          // Pack in a small L1-resident scratch buffer, then stream sequentially to write-combined memory.
          if (uboPackScratch_.size() < size) uboPackScratch_.resize(std::max<size_t>(size, 4096u));
          uint8_t *ptr = uboPackScratch_.data();
          std::memset(ptr, 0, size);
          packShaderUniforms(sh, view, vmc, draw, dmc, ptr, size);
          std::memcpy(mapped, ptr, size);
          sh.lastUboFrameIdx = frameIndex_;
          sh.lastUboFrameGen = fs.frameGen;
          sh.lastUboViewSeq = currentViewSeq_;
          sh.lastUboUniformVer = uniformTableVersion_;
          sh.lastUboWriteSeq = uniformWriteSeq_;
          sh.lastUboOffset = offset;
        }
        dynOffsets[dynCount++] = static_cast<uint32_t>(offset);
        ka = reinterpret_cast<uint64_t>(fs.uboBuffer);
        kb = size;
        if (!cacheable) {
          descriptorBuffers_[i] = {fs.uboBuffer, 0, size};
          auto &w = descriptorWrites_[i];
          w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
          w.dstBinding = d.layout.binding;
          w.descriptorCount = 1;
          w.descriptorType = dtype;
          w.pBufferInfo = &descriptorBuffers_[i];
        }
      } else {
        unsigned slot = d.slot;
        // RenderDragon can select the texture unit at draw time via a sampler uniform.
        const uint16_t samplerHandle = program.samplerUniformHandles[i];
        if (samplerHandle != 0xffffu) {
          auto uit = uniforms_.find(samplerHandle);
          if (uit != uniforms_.end()) {
            const auto &u = uit->second;
            unsigned ov = 0;
            if (u.updated && u.type == bgfx::UniformType::Sampler && u.data.size() >= sizeof(ov)) {
              std::memcpy(&ov, u.data.data(), sizeof(ov));
              if (ov < 32u) {
                if (anyStageMask & (1u << ov)) slot = ov;
              } else if (hasHighOrNonTex) {
                for (unsigned j = 0; j < draw.numBindings; ++j)
                  if (draw.bindings[j].stage == ov) {
                    slot = ov;
                    break;
                  }
              }
            }
          }
        }
        const WyvernDrawBinding *resource = nullptr;
        if (dtype == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER && slot < 16u) {
          resource = (texStageMask & (1u << slot)) ? texByStage[slot] : nullptr;
        } else if (hasHighOrNonTex) {
          for (unsigned j = 0; j < draw.numBindings; ++j) {
            const auto &b = draw.bindings[j];
            if (b.stage != slot) continue;
            if ((dtype == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER && b.type == 3) ||
                (dtype == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE && b.type == 0) ||
                (dtype == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER &&
                 (b.type == 1 || b.type == 2 || b.type == 4))) {
              resource = &b;
              break;
            }
          }
        }
        if (dtype == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) {
          if (!resource) return false;
          auto *map = resource->type == 4   ? &storageBuffers_
                      : resource->type == 1 ? &indexBuffers_
                      : resource->type == 2 ? &vertexBuffers_
                                            : nullptr;
          if (!map) return false;
          auto it = map->find(resource->handle);
          if (it == map->end() || it->second.size > limits_.maxStorageBufferRange) return false;
          VkPipelineStageFlags stage = 0;
          if (d.layout.stageFlags & VK_SHADER_STAGE_VERTEX_BIT) stage |= VK_PIPELINE_STAGE_VERTEX_SHADER_BIT;
          if (d.layout.stageFlags & VK_SHADER_STAGE_FRAGMENT_BIT) stage |= VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
          if (d.layout.stageFlags & VK_SHADER_STAGE_COMPUTE_BIT) stage |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
          markBufferUse(it->second, stage);
          it->second.usedAsDescriptor = true;
          ka = reinterpret_cast<uint64_t>(it->second.buffer);
          kb = it->second.size;
          if (!cacheable) {
            descriptorBuffers_[i] = {it->second.buffer, 0, it->second.size};
            auto &w = descriptorWrites_[i];
            w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w.dstBinding = d.layout.binding;
            w.descriptorCount = 1;
            w.descriptorType = dtype;
            w.pBufferInfo = &descriptorBuffers_[i];
          }
        } else if (dtype == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) {
          if (!draw.compute || !resource || resource->type != 0 || resource->access > 2) return false;
          auto it = textures_.find(resource->handle);
          if (it == textures_.end()) return false;
          auto &tex = it->second;
          unsigned mip = resource->mip;
          if (!tex.storage || mip >= tex.numMips ||
              (resource->format != 93 && resource->format != tex.bgfxFormat))
            return false;
          if (!tex.storageViews[mip]) {
            VkImageViewCreateInfo iv{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            iv.image = tex.image;
            iv.format = tex.format;
            iv.viewType = tex.depth > 1       ? VK_IMAGE_VIEW_TYPE_3D
                          : tex.numLayers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY
                                              : VK_IMAGE_VIEW_TYPE_2D;
            iv.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, mip, 1, 0, tex.numLayers};
            if (vk_.createImageView(device_, &iv, nullptr, &tex.storageViews[mip]) != VK_SUCCESS) return false;
          }
          tex.lastUse = nextSerial_;
          ka = reinterpret_cast<uint64_t>(tex.storageViews[mip]);
          kb = 1;
          if (!cacheable) {
            descriptorImages_[i] = {VK_NULL_HANDLE, tex.storageViews[mip], VK_IMAGE_LAYOUT_GENERAL};
            auto &w = descriptorWrites_[i];
            w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w.dstBinding = d.layout.binding;
            w.descriptorCount = 1;
            w.descriptorType = dtype;
            w.pImageInfo = &descriptorImages_[i];
          }
        } else {
          // Sampling the texture being drawn to is undefined in Vulkan. Only textures the program really
          // reads get here; stale bindings are harmless.
          // shortcut: the draw is skipped, copy the attachment first if a tester log shows a visible one.
          if (activeTarget_ && resource)
            for (const auto &a : activeTarget_->attachments)
              if (a.handle.idx == resource->handle) return reject("draw samples its own render target");
          auto it = resource ? textures_.find(resource->handle) : textures_.end();
          auto &tex = resource && resource->type == 3 && it != textures_.end() && it->second.view ? it->second
                                                                                                  : fallbackTex_;
          tex.lastUse = nextSerial_;
          if (tex.placeholder && !drawStats_.pink++ && !pinkLogged_) {
            pinkLogged_ = true;
            logInfo("the game drew its pink missing-texture placeholder: texture " + std::to_string(resource->handle) +
                    " (" + std::to_string(tex.width) + "x" + std::to_string(tex.height) + "), program " +
                    std::to_string(draw.program) + ", slot " + std::to_string(slot));
          }
          uint32_t flags = resource ? resource->flags : 0;
          if (hasSepSampler && slot < 32)
            for (unsigned j = 0; j < draw.numBindings; ++j) {
              const auto &b = draw.bindings[j];
              if (b.type == 9 && (b.stageBitmask & (1u << slot))) flags = b.flags;
            }
          if (flags & 0x20000000u) flags = tex.flags;
          auto sampler = resource ? samplerFor(flags, tex) : defaultSampler_;
          if (!sampler) return false;
          ka = reinterpret_cast<uint64_t>(tex.view);
          kb = reinterpret_cast<uint64_t>(sampler);
          if (!cacheable) {
            descriptorImages_[i] = {sampler, tex.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            auto &w = descriptorWrites_[i];
            w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w.dstBinding = d.layout.binding;
            w.descriptorCount = 1;
            w.descriptorType = dtype;
            w.pImageInfo = &descriptorImages_[i];
          }
        }
      }
      if (cacheable) {
        probeA[i] = ka;
        probeB[i] = kb;
        keyHash ^= ka;
        keyHash *= 1099511628211ULL;
        keyHash ^= kb;
        keyHash *= 1099511628211ULL;
      }
    }

    VkDescriptorSet set = VK_NULL_HANDLE;
    uint32_t insertSlot = UINT32_MAX;
    const bool useFastProg = cacheable && count <= 6u;
    if (useFastProg && draw.program < fs.fastDescByProg.size()) {
      const auto &fd = fs.fastDescByProg[draw.program];
      if (fd.gen == fs.descCacheGen && fd.hash == keyHash && fd.count == count &&
          std::memcmp(fd.a, probeA, count * sizeof(uint64_t)) == 0 &&
          std::memcmp(fd.b, probeB, count * sizeof(uint64_t)) == 0) {
        set = fd.set;
        ++drawStats_.descCacheHits;
      }
    }
    if (set == VK_NULL_HANDLE && cacheable && !fs.descCache.empty()) {
      const uint32_t mask = kDescCacheCapacity - 1;
      // FNV only carries upward and the keys end in zeros, so the low bits barely vary.
      uint32_t slotIdx = static_cast<uint32_t>(keyHash >> 32) & mask;
      for (uint32_t step = 0; step < 8; ++step) {
        const auto &e = fs.descCache[slotIdx];
        if (e.gen != fs.descCacheGen) {
          insertSlot = slotIdx;
          break;
        }
        if (e.hash == keyHash && e.program == draw.program && e.count == count &&
            std::memcmp(e.a, probeA, count * sizeof(uint64_t)) == 0 &&
            std::memcmp(e.b, probeB, count * sizeof(uint64_t)) == 0) {
          set = e.set;
          ++drawStats_.descCacheHits;
          if (useFastProg) {
            if (draw.program >= fs.fastDescByProg.size()) fs.fastDescByProg.resize(size_t(draw.program) + 1);
            auto &fd = fs.fastDescByProg[draw.program];
            fd.hash = keyHash;
            fd.gen = fs.descCacheGen;
            fd.count = static_cast<uint8_t>(count);
            fd.set = set;
            std::memcpy(fd.a, probeA, count * sizeof(uint64_t));
            std::memcpy(fd.b, probeB, count * sizeof(uint64_t));
          }
          break;
        }
        slotIdx = (slotIdx + 1) & mask;
      }
    }

    if (set == VK_NULL_HANDLE) {
      VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
      ai.descriptorPool = fs.descPool;
      ai.descriptorSetCount = 1;
      ai.pSetLayouts = &program.set;
      if (vk_.allocateDescriptorSets(device_, &ai, &set) != VK_SUCCESS) return false;
      ++fs.descPoolUsed;
      if (cacheable) {
        VkDescriptorImageInfo imgs[kDescCacheMaxBindings];
        VkDescriptorBufferInfo bufs[kDescCacheMaxBindings];
        VkWriteDescriptorSet ws[kDescCacheMaxBindings];
        for (size_t i = 0; i < count; ++i) {
          const auto &d = program.bindings[i];
          const VkDescriptorType dtype = d.layout.descriptorType;
          auto &w = ws[i];
          w = VkWriteDescriptorSet{};
          w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
          w.dstSet = set;
          w.dstBinding = d.layout.binding;
          w.descriptorCount = 1;
          w.descriptorType = dtype;
          if (dtype == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC ||
              dtype == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) {
            bufs[i] = {reinterpret_cast<VkBuffer>(probeA[i]), 0, probeB[i]};
            w.pBufferInfo = &bufs[i];
          } else if (dtype == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) {
            imgs[i] = {VK_NULL_HANDLE, reinterpret_cast<VkImageView>(probeA[i]), VK_IMAGE_LAYOUT_GENERAL};
            w.pImageInfo = &imgs[i];
          } else {
            imgs[i] = {reinterpret_cast<VkSampler>(probeB[i]), reinterpret_cast<VkImageView>(probeA[i]),
                       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            w.pImageInfo = &imgs[i];
          }
        }
        vk_.updateDescriptorSets(device_, static_cast<uint32_t>(count), ws, 0, nullptr);
        if (insertSlot != UINT32_MAX) {
          auto &dstEntry = fs.descCache[insertSlot];
          dstEntry.hash = keyHash;
          dstEntry.gen = fs.descCacheGen;
          dstEntry.set = set;
          dstEntry.program = draw.program;
          dstEntry.count = static_cast<uint8_t>(count);
          std::memcpy(dstEntry.a, probeA, count * sizeof(uint64_t));
          std::memcpy(dstEntry.b, probeB, count * sizeof(uint64_t));
        }
        if (useFastProg) {
          if (draw.program >= fs.fastDescByProg.size()) fs.fastDescByProg.resize(size_t(draw.program) + 1);
          auto &fd = fs.fastDescByProg[draw.program];
          fd.hash = keyHash;
          fd.gen = fs.descCacheGen;
          fd.count = static_cast<uint8_t>(count);
          fd.set = set;
          std::memcpy(fd.a, probeA, count * sizeof(uint64_t));
          std::memcpy(fd.b, probeB, count * sizeof(uint64_t));
        }
      } else {
        for (size_t i = 0; i < count; ++i) descriptorWrites_[i].dstSet = set;
        vk_.updateDescriptorSets(device_, static_cast<uint32_t>(count), descriptorWrites_.data(), 0, nullptr);
      }
    }

    if (!draw.compute && cmdState && cmdState->descSet == set && cmdState->descLayout == program.layout &&
        cmdState->descDynCount == dynCount &&
        (dynCount == 0 || std::memcmp(cmdState->descDynOffsets, dynOffsets, dynCount * sizeof(uint32_t)) == 0)) {
      ++drawStats_.bindSkips;
      return true;
    }
    vk_.cmdBindDescriptorSets(fs.cmd,
                              draw.compute ? VK_PIPELINE_BIND_POINT_COMPUTE : VK_PIPELINE_BIND_POINT_GRAPHICS,
                              program.layout, 0, 1, &set, dynCount, dynCount ? dynOffsets : nullptr);
    if (!draw.compute && cmdState) {
      cmdState->descSet = set;
      cmdState->descLayout = program.layout;
      cmdState->descDynCount = dynCount;
      if (dynCount) std::memcpy(cmdState->descDynOffsets, dynOffsets, dynCount * sizeof(uint32_t));
    }
    return true;
  }

  void syncDispatch(VkCommandBuffer cmd) {
    constexpr VkPipelineStageFlags kStages =
        VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_VERTEX_INPUT_BIT |
        VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                            VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT |
                            VK_ACCESS_INDEX_READ_BIT | VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT |
                            VK_ACCESS_TRANSFER_WRITE_BIT;
    vk_.cmdPipelineBarrier(cmd, kStages & ~(VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_VERTEX_INPUT_BIT),
                           kStages, 0, 1, &barrier, 0, nullptr, 0, nullptr);
  }

  bool dispatch(FrameSync &fs, const WyvernViewPass &view, ViewMatCache &vmc, const WyvernDrawCall &draw) {
    auto it = programs_.find(draw.program);
    if (it == programs_.end() || !it->second.compute || !hasShader(it->second.vsh)) return false;
    auto &prog = it->second;
    prog.lastUse = nextSerial_;
    auto &cs = shaders_.at(prog.vsh.idx);
    cs.lastUse = nextSerial_;
    if (!bindResources(fs, view, vmc, draw, prog, &cs, nullptr, nullptr)) return false;
    vk_.cmdBindPipeline(fs.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, prog.compute);
    dispatchStorage_.clear();
    for (unsigned i = 0; i < draw.numBindings; ++i) {
      const auto &b = draw.bindings[i];
      if (b.type != 0) continue;
      auto tex = textures_.find(b.handle);
      if (tex == textures_.end() || !tex->second.storage) return false;
      auto *t = &tex->second;
      if (std::find(dispatchStorage_.begin(), dispatchStorage_.end(), t) != dispatchStorage_.end()) continue;
      for (unsigned j = 0; j < draw.numBindings; ++j)
        if (draw.bindings[j].handle == b.handle && draw.bindings[j].type == 3) return false;
      dispatchStorage_.push_back(t);
    }
    // Everything that can refuse the dispatch comes before the first layout change.
    auto buf = vertexBuffers_.end();
    unsigned available = 0;
    if (draw.indirectBuffer != 0xffff) {
      buf = vertexBuffers_.find(draw.indirectBuffer);
      if (buf == vertexBuffers_.end()) return false;
      available = buf->second.size / 32;
      if (draw.startIndirect >= available) return false;
    } else {
      for (unsigned i = 0; i < 3; ++i)
        if (draw.groups[i] > limits_.maxComputeWorkGroupCount[i]) return false;
    }
    for (auto *t : dispatchStorage_) {
      t->lastUse = nextSerial_;
      transition(fs.cmd, *t, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
    }
    syncDispatch(fs.cmd);
    if (draw.indirectBuffer != 0xffff) {
      markBufferUse(buf->second, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT);
      unsigned n = std::min<unsigned>(available - draw.startIndirect, draw.numIndirect);
      for (unsigned i = 0; i < n; ++i) {
        if (i) syncDispatch(fs.cmd);
        vk_.cmdDispatchIndirect(fs.cmd, buf->second.buffer, VkDeviceSize(i + draw.startIndirect) * 32);
      }
    } else {
      vk_.cmdDispatch(fs.cmd, draw.groups[0], draw.groups[1], draw.groups[2]);
    }
    syncDispatch(fs.cmd);
    for (auto *t : dispatchStorage_)
      transition(fs.cmd, *t, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    return true;
  }

  // Debug: "Save log to Downloads" asks for PNGs of mip 0 of the largest 2D textures and all cube
  // faces plus wyvern-textures.txt, then logs the bindings of the next frame's first 40 draws.
  int dumpDrawsLeft_ = 0;

  void logDrawBindings(const WyvernDrawCall &draw, const ProgramResource &prog) {
    if (dumpDrawsLeft_ <= 0) return;
    --dumpDrawsLeft_;
    std::string line = "texdump draw program=" + std::to_string(draw.program) +
                       " vsh=" + std::to_string(prog.vsh.idx) + " fsh=" + std::to_string(prog.fsh.idx);
    for (uint32_t i = 0; draw.bindings && i < draw.numBindings; ++i)
      line += " [stage" + std::to_string(draw.bindings[i].stage) + " type" + std::to_string(draw.bindings[i].type) +
              " tex" + std::to_string(draw.bindings[i].handle) + "]";
    logInfo(line);
  }

  void serviceTextureDump() {
    using namespace wyvern::texdump;
    const int st = state.load();
    if (st == 2) {
      dumpDrawsLeft_ = 0;
      state = 3;
      return;
    }
    if (st != 1) return;
    std::string out;
    {
      std::lock_guard lock(dirMutex);
      out = dir;
    }
    try {
      dumpTextures(out);
    } catch (const std::exception &e) {
      logInfo(std::string("texdump failed: ") + e.what());
    }
    dumpDrawsLeft_ = 40;
    state = 2;
  }

  void dumpTextures(const std::string &out) {
    if (!pendingImageOps_.empty()) flushPendingUploadsOneShot();
    constexpr size_t kBudget = 32u << 20;
    constexpr size_t kMax2D = 16;
    std::vector<uint16_t> order;
    for (auto &kv : textures_) order.push_back(kv.first);
    std::sort(order.begin(), order.end(), [&](uint16_t a, uint16_t b) {
      const auto &x = textures_[a], &y = textures_[b];
      return uint64_t(x.width) * x.height > uint64_t(y.width) * y.height;
    });
    std::string index = "handle  size  format(vk)  bgfxFormat  mips  cube  layers  dumped\n";
    size_t used = 0, n2D = 0;
    for (uint16_t h : order) {
      auto &t = textures_[h];
      std::string why;
      const bool rgba = t.format == VK_FORMAT_R8G8B8A8_UNORM || t.format == VK_FORMAT_R8G8B8A8_SRGB;
      const bool bgra = t.format == VK_FORMAT_B8G8R8A8_UNORM || t.format == VK_FORMAT_B8G8R8A8_SRGB;
      const uint32_t faces = t.cube ? 6 : 1;
      const size_t bytes = size_t(t.width) * t.height * 4 * faces;
      if (!t.image) why = "no image";
      else if (t.isDepth || t.depth > 1 || t.external) why = "depth/3d/external";
      else if (!rgba && !bgra) why = "format not RGBA8/BGRA8";
      else if (!t.cube && t.numLayers > 1) why = "array";
      else if (t.cube && t.numLayers < 6) why = "bad cube";
      else if (!t.cube && n2D >= kMax2D) why = "over 2D limit";
      else if (used + bytes > kBudget) why = "over byte budget";
      std::string result = why.empty() ? "yes" : "no: " + why;
      if (why.empty()) {
        std::vector<uint8_t> px(bytes);
        VkBufferImageCopy regions[6]{};
        for (uint32_t f = 0; f < faces; ++f) {
          regions[f].bufferOffset = size_t(f) * t.width * t.height * 4;
          regions[f].imageExtent = {t.width, t.height, 1};
          regions[f].imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, f, 1};
        }
        BufferResource staging{};
        bool ok = createHostVisibleBuffer(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 0, false, nullptr, staging);
        if (ok) {
          ok = runOneShotCommand([&](VkCommandBuffer cmd) {
            transition(cmd, t, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, 0, 1);
            vk_.cmdCopyImageToBuffer(cmd, t.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, staging.buffer, faces, regions);
            transition(cmd, t, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 1);
          });
          if (ok) std::memcpy(px.data(), staging.mapped, bytes);
          vk_.destroyBuffer(device_, staging.buffer, nullptr);
          freeSlice(staging.memory);
        }
        if (!ok) {
          result = "no: readback failed";
        } else {
          if (bgra)
            for (size_t i = 0; i < bytes; i += 4) std::swap(px[i], px[i + 2]);
          result = "yes";
          for (uint32_t f = 0; f < faces; ++f) {
            const auto png = texdump::encodePng(px.data() + size_t(f) * t.width * t.height * 4, t.width, t.height);
            const std::string name = "wyvern-tex-" + std::to_string(h) + (t.cube ? "-f" + std::to_string(f) : "") + ".png";
            if (texdump::writeFile(out + "/" + name, png.data(), png.size())) result += " " + name;
            else result = "no: write failed";
          }
          used += bytes;
          if (!t.cube) ++n2D;
        }
      }
      index += std::to_string(h) + "  " + std::to_string(t.width) + "x" + std::to_string(t.height) + "  " +
               std::to_string(t.format) + "  " + std::to_string(t.bgfxFormat) + "  " + std::to_string(t.numMips) +
               "  " + (t.cube ? "cube" : "2d") + "  " + std::to_string(t.numLayers) + "  " + result + "\n";
    }
    const bool ok = texdump::writeFile(out + "/wyvern-textures.txt", index.data(), index.size());
    logInfo("texdump: " + std::to_string(order.size()) + " textures, " + std::to_string(used) + " bytes dumped, index " +
            (ok ? "written" : "FAILED") + " in " + out);
  }

  bool recordDrawCall(FrameSync &fs, const WyvernViewPass &vp, ViewMatCache &vmc, const WyvernDrawCall &draw,
                      const VkRect2D &sc, const Target &target, CmdStateCache &cmdState) {
    if (failedPrograms_.count(draw.program)) {
      ++drawStats_.pipeline;
      return false;
    }
    auto pit = programs_.find(draw.program);
    if (pit == programs_.end() || !pit->second.valid) {
      // bgfx touch commands can carry a dummy program but no geometry.
      if (!draw.streamMask && !draw.numVertices) return false;
      return reject("draw program unavailable");
    }
    auto vsit = shaders_.find(pit->second.vsh.idx);
    auto fsit = shaders_.find(pit->second.fsh.idx);
    if (vsit == shaders_.end() || fsit == shaders_.end()) {
      if (failedShaders_.count(pit->second.vsh.idx) || failedShaders_.count(pit->second.fsh.idx)) {
        ++drawStats_.pipeline;
        return false;
      }
      return reject("missing draw shader");
    }
    if (vsit->second.module == VK_NULL_HANDLE || fsit->second.module == VK_NULL_HANDLE) return false;

    if (pit->second.compute) return false;
    pit->second.lastUse = nextSerial_;
    vsit->second.lastUse = nextSerial_;
    fsit->second.lastUse = nextSerial_;
    logDrawBindings(draw, pit->second);

    auto bindVb = [&](uint32_t binding, VkBuffer buf, VkDeviceSize off) {
      if (cmdState.vbs[binding] == buf && cmdState.vbOffsets[binding] == off) {
        ++drawStats_.bindSkips;
        return;
      }
      vk_.cmdBindVertexBuffers(fs.cmd, binding, 1, &buf, &off);
      cmdState.vbs[binding] = buf;
      cmdState.vbOffsets[binding] = off;
    };

    std::array<const WyvernRdVertexLayout *, 4> layouts{};
    uint32_t maxVerts = UINT32_MAX;
    for (unsigned i = 0; i < 4; ++i) {
      if (!(draw.streamMask & (1u << i))) continue;
      const auto &stream = draw.streams[i];
      auto vb = vertexBuffers_.find(stream.vertexBuffer);
      if (vb == vertexBuffers_.end()) return reject("missing draw vertex buffer");
      auto layout =
          rdVertexLayouts_.find(stream.layoutHandle == 0xffff ? vb->second.layoutHandle : stream.layoutHandle);
      if (layout == rdVertexLayouts_.end()) return reject("missing draw layout");
      layouts[i] = &layout->second;
      unsigned stride = layouts[i]->stride;
      VkDeviceSize offset = VkDeviceSize(stream.startVertex) * stride;
      if (!stride || stride > limits_.maxVertexInputBindingStride || offset >= vb->second.size) return false;
      maxVerts = std::min(maxVerts, uint32_t((vb->second.size - offset) / stride));
      markBufferUse(vb->second, VK_PIPELINE_STAGE_VERTEX_INPUT_BIT);
      bindVb(i, vb->second.buffer, offset);
    }
    if (draw.instanceStride) {
      auto vb = vertexBuffers_.find(draw.instanceBuffer);
      VkDeviceSize offset = draw.instanceOffset;
      if (vb == vertexBuffers_.end() || draw.instanceStride > limits_.maxVertexInputBindingStride ||
          offset + VkDeviceSize(draw.instanceStride) * draw.numInstances > vb->second.size)
        return false;
      markBufferUse(vb->second, VK_PIPELINE_STAGE_VERTEX_INPUT_BIT);
      bindVb(4, vb->second.buffer, offset);
    }
    VkPipeline pipe = getOrCreatePipeline(draw, pit->second, vsit->second, fsit->second, layouts, target);
    if (pipe == VK_NULL_HANDLE) {
      // One bad program must not disable the renderer: skip its draws, log it once.
      ++drawStats_.pipeline;
      logPipelineFailure(draw, pit->second, vsit->second, fsit->second, layouts, target);
      return false;
    }
    if (zeroVertex_.buffer) {
      bindVb(5, zeroVertex_.buffer, 0);
    }

    if (!bindResources(fs, vp, vmc, draw, pit->second, &vsit->second, &fsit->second, &cmdState))
      return reject("draw descriptor allocation or binding failed");

    if (!cmdState.scissorSet ||
        cmdState.scissor.offset.x != sc.offset.x || cmdState.scissor.offset.y != sc.offset.y ||
        cmdState.scissor.extent.width != sc.extent.width || cmdState.scissor.extent.height != sc.extent.height) {
      vk_.cmdSetScissor(fs.cmd, 0, 1, &sc);
      cmdState.scissor = sc;
      cmdState.scissorSet = true;
    } else {
      ++drawStats_.bindSkips;
    }
    auto usesBlendConst = [](uint64_t state) {
      const uint32_t b = static_cast<uint32_t>((state & BGFX_STATE_BLEND_MASK) >> BGFX_STATE_BLEND_SHIFT);
      if (!b) return false;
      for (unsigned s = 0; s < 16; s += 4) {
        const uint32_t f = (b >> s) & 0xfu;
        if (f == 12u || f == 13u) return true;
      }
      return false;
    };
    if (usesBlendConst(draw.stateFlags)) {
      if (!cmdState.blendSet || cmdState.blendRgba != draw.rgba) {
        float blend[4];
        for (unsigned i = 0; i < 4; ++i)
          blend[i] = float((draw.rgba >> (24 - 8 * i)) & 255) / 255;
        vk_.cmdSetBlendConstants(fs.cmd, blend);
        cmdState.blendRgba = draw.rgba;
        cmdState.blendSet = true;
      } else {
        ++drawStats_.bindSkips;
      }
    }
    const float clampVal = biasClamp_ ? draw.biasClamp : 0.f;
    if (!cmdState.depthBiasSet || cmdState.depthBias != draw.depthBias ||
        cmdState.biasClamp != clampVal || cmdState.biasSlope != draw.biasSlope) {
      vk_.cmdSetDepthBias(fs.cmd, float(draw.depthBias), clampVal, draw.biasSlope);
      cmdState.depthBias = draw.depthBias;
      cmdState.biasClamp = clampVal;
      cmdState.biasSlope = draw.biasSlope;
      cmdState.depthBiasSet = true;
    } else {
      ++drawStats_.bindSkips;
    }

    if (cmdState.pipeline != pipe) {
      vk_.cmdBindPipeline(fs.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
      cmdState.pipeline = pipe;
    } else {
      ++drawStats_.bindSkips;
    }

    auto bindIb = [&](VkBuffer buf, VkIndexType idxType) {
      if (cmdState.ibBound && cmdState.ib == buf && cmdState.ibType == idxType) {
        ++drawStats_.bindSkips;
        return;
      }
      vk_.cmdBindIndexBuffer(fs.cmd, buf, 0, idxType);
      cmdState.ib = buf;
      cmdState.ibType = idxType;
      cmdState.ibBound = true;
    };

    if (draw.indirectBuffer != 0xffff) {
      auto buf = vertexBuffers_.find(draw.indirectBuffer);
      if (buf == vertexBuffers_.end() || draw.startIndirect >= buf->second.size / 32) return false;
      markBufferUse(buf->second, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT);
      auto n = std::min<unsigned>(draw.numIndirect, buf->second.size / 32 - draw.startIndirect);
      if (draw.indexBuffer != 0xffff) {
        auto ib = indexBuffers_.find(draw.indexBuffer);
        if (ib == indexBuffers_.end()) return false;
        markBufferUse(ib->second, VK_PIPELINE_STAGE_VERTEX_INPUT_BIT);
        bindIb(ib->second.buffer, draw.indexSize == 4 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
      }
      for (unsigned i = 0; i < n; ++i) {
        VkDeviceSize offset = VkDeviceSize(draw.startIndirect + i) * 32;
        if (draw.indexBuffer != 0xffff)
          vk_.cmdDrawIndexedIndirect(fs.cmd, buf->second.buffer, offset, 1, 32);
        else
          vk_.cmdDrawIndirect(fs.cmd, buf->second.buffer, offset, 1, 32);
      }
      return n != 0;
    }
    const uint32_t instances = draw.numInstances;
    if (draw.indexBuffer != 0xffffu) {
      auto ibit = indexBuffers_.find(draw.indexBuffer);
      if (ibit == indexBuffers_.end() || !ibit->second.buffer) return reject("missing draw index buffer");
      const VkIndexType idxType = (draw.indexSize == 4u) ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
      const uint32_t strideBytes = (draw.indexSize == 4u) ? 4u : 2u;
      const uint32_t maxIndices = static_cast<uint32_t>(ibit->second.size / strideBytes);
      const uint32_t count = (draw.numIndices == UINT32_MAX)
                                 ? (maxIndices > draw.startIndex ? maxIndices - draw.startIndex : 0u)
                                 : std::min<uint32_t>(draw.numIndices,
                                                      maxIndices > draw.startIndex ? maxIndices - draw.startIndex : 0u);
      if (count == 0) return false;
      markBufferUse(ibit->second, VK_PIPELINE_STAGE_VERTEX_INPUT_BIT);
      bindIb(ibit->second.buffer, idxType);
      vk_.cmdDrawIndexed(fs.cmd, count, instances, draw.startIndex, 0, 0);
    } else {
      if (draw.numVertices == UINT32_MAX && maxVerts == UINT32_MAX) return false;
      const uint32_t count = (draw.numVertices == UINT32_MAX) ? maxVerts : std::min<uint32_t>(draw.numVertices, maxVerts);
      if (count == 0) return false;
      vk_.cmdDraw(fs.cmd, count, instances, 0, 0);
    }
    return true;
  }

  // Called once per present: save the pipeline cache from a worker thread after 32 new pipelines or
  // 60 s with any new pipeline, so a crash or kill does not lose a session's worth of compiles.
  void maybeSavePipelineCacheAsync() {
    if (!pipelinesSinceSave_ || pipelineCachePath_.empty() || cacheSaveBusy_.load()) return;
    const auto now = std::chrono::steady_clock::now();
    if (pipelinesSinceSave_ < 32 && now - lastCacheSave_ < std::chrono::seconds(60)) return;
    if (cacheSaver_.joinable()) cacheSaver_.join();
    lastCacheSave_ = now;
    cacheSaveBusy_ = true;
    cacheSaver_ = std::thread([this] {
      savePipelineCacheToDisk();
      cacheSaveBusy_ = false;
    });
  }

  void savePipelineCacheToDisk() {
    std::lock_guard<std::mutex> lock(cacheSaveMutex_);
    pipelinesSinceSave_ = 0;
    if (pipelineCachePath_.empty() || device_ == VK_NULL_HANDLE || pipelineCache_ == VK_NULL_HANDLE ||
        !vk_.getPipelineCacheData) {
      return;
    }
    size_t sz = 0;
    if (vk_.getPipelineCacheData(device_, pipelineCache_, &sz, nullptr) != VK_SUCCESS || sz == 0 || sz > 64 * 1024 * 1024) {
      return;
    }
    std::vector<uint8_t> blob(sz);
    if (vk_.getPipelineCacheData(device_, pipelineCache_, &sz, blob.data()) != VK_SUCCESS) {
      return;
    }
    const std::string tmpPath = pipelineCachePath_ + ".tmp";
    std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
    if (out.is_open()) {
      out.write(reinterpret_cast<const char *>(blob.data()), static_cast<std::streamsize>(sz));
      out.close();
      std::rename(tmpPath.c_str(), pipelineCachePath_.c_str());
    }
  }

  void destroyPipelines() {
    if (device_ == VK_NULL_HANDLE) return;
    lastPipeValid_ = false;
    lastPipe_ = VK_NULL_HANDLE;
    fastPipeByProgram_.clear();
    for (auto &kv : pipelines_) {
      if (kv.second != VK_NULL_HANDLE) {
        vk_.destroyPipeline(device_, kv.second, nullptr);
      }
    }
    pipelines_.clear();
  }

  void releaseScene(FrameSync &fs) {
    if (fs.sceneFb) vk_.destroyFramebuffer(device_, fs.sceneFb, nullptr);
    auto &tex = fs.sceneColor;
    if (tex.view) vk_.destroyImageView(device_, tex.view, nullptr);
    if (tex.image) vk_.destroyImage(device_, tex.image, nullptr);
    if (tex.memory) freeSlice(tex.memory);
    tex = {};
    fs.sceneFb = VK_NULL_HANDLE;
  }

  bool prepareScene(FrameSync &fs, VkExtent2D extent) {
    auto &tex = fs.sceneColor;
    if (fs.sceneFb && tex.width == extent.width && tex.height == extent.height) return true;
    // This slot's fence has signalled. Other slots can finish rendering at the old size.
    releaseScene(fs);
    tex.width = extent.width;
    tex.height = extent.height;
    tex.format = swapchainFormat_;
    tex.features = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT;
    if (!createTextureImage(tex, nullptr, 0)) return false;
    cancelPendingImageOps(tex.image);  // The scene clear pass owns the initial layout.
    VkImageView views[]{tex.view, depthView_};
    VkFramebufferCreateInfo fb{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fb.renderPass = renderPass_;  // compatible with every swapchain pass variant
    fb.attachmentCount = 2;
    fb.pAttachments = views;
    fb.width = extent.width;
    fb.height = extent.height;
    fb.layers = 1;
    if (vk_.createFramebuffer(device_, &fb, nullptr, &fs.sceneFb) == VK_SUCCESS) return true;
    releaseScene(fs);
    return false;
  }

  void destroySwapchainViewsAndPass() {
    if (device_ == VK_NULL_HANDLE) return;
    destroyPipelines();
    for (auto fb : framebuffers_) {
      if (fb != VK_NULL_HANDLE) vk_.destroyFramebuffer(device_, fb, nullptr);
    }
    framebuffers_.clear();
    for (auto &fs : frames_) releaseScene(fs);
    for (const auto &kv : swapchainPassVariants_) {
      if (kv.second && kv.second != renderPass_ && kv.second != resumePass_)
        vk_.destroyRenderPass(device_, kv.second, nullptr);
    }
    swapchainPassVariants_.clear();
    if (resumePass_) vk_.destroyRenderPass(device_, resumePass_, nullptr);
    resumePass_ = VK_NULL_HANDLE;
    if (renderPass_ != VK_NULL_HANDLE) {
      vk_.destroyRenderPass(device_, renderPass_, nullptr);
      renderPass_ = VK_NULL_HANDLE;
    }
    if (depthView_ != VK_NULL_HANDLE) {
      vk_.destroyImageView(device_, depthView_, nullptr);
      depthView_ = VK_NULL_HANDLE;
    }
    if (depthImage_ != VK_NULL_HANDLE) {
      vk_.destroyImage(device_, depthImage_, nullptr);
      depthImage_ = VK_NULL_HANDLE;
    }
    if (depthMemory_ != VK_NULL_HANDLE) {
      vk_.freeMemory(device_, depthMemory_, nullptr);
      depthMemory_ = VK_NULL_HANDLE;
    }
    for (auto iv : swapchainViews_) {
      if (iv != VK_NULL_HANDLE) vk_.destroyImageView(device_, iv, nullptr);
    }
    for (auto s : renderFinished_)
      if (s) vk_.destroySemaphore(device_, s, nullptr);
    renderFinished_.clear();
    swapchainViews_.clear();
    swapchainImages_.clear();
    lastSwapchainImageValid_ = false;
  }

  void destroySwapchainResources() {
    destroySwapchainViewsAndPass();
    if (device_ != VK_NULL_HANDLE && swapchain_ != VK_NULL_HANDLE) {
      vk_.destroySwapchainKHR(device_, swapchain_, nullptr);
      swapchain_ = VK_NULL_HANDLE;
    }
  }

  void shutdown() {
    if (cacheSaver_.joinable()) cacheSaver_.join();
    if (device_ != VK_NULL_HANDLE && vk_.deviceWaitIdle) {
      vk_.deviceWaitIdle(device_);
    }

    if (device_ != VK_NULL_HANDLE) {
      savePipelineCacheToDisk();
      destroyPipelines();

      for (auto *map : {&indexBuffers_, &vertexBuffers_, &storageBuffers_}) {
        for (const auto &kv : *map) {
          freeBuffer(kv.second);
          if (kv.second.spare.buffer) freeBuffer(kv.second.spare);
        }
        map->clear();
      }
      for (auto &fs : frames_)
        for (const auto &buf : fs.retired) freeBuffer(buf);
      pendingImageOps_.clear();
      pendingBufferCopies_.clear();
      stagingSlices_.clear();
      for (const auto &ov : pendingOverflowStaging_) freeBuffer(ov);
      pendingOverflowStaging_.clear();
    pendingOverflowBytes_ = 0;
      if (stagingRing_.buffer != VK_NULL_HANDLE) {
        freeBuffer(stagingRing_);
        stagingRing_ = {};
      }
      reapRetired(UINT64_MAX);
      if (zeroVertex_.buffer) vk_.destroyBuffer(device_, zeroVertex_.buffer, nullptr);
      if (zeroVertex_.memory) freeSlice(zeroVertex_.memory);
      zeroVertex_ = {};

      for (auto &kv : offscreenFbs_)
        releaseTarget(kv.second, true);
      for (auto &kv : textures_) {
        for (auto iv : kv.second.storageViews)
          if (iv) vk_.destroyImageView(device_, iv, nullptr);
        if (kv.second.view != VK_NULL_HANDLE) vk_.destroyImageView(device_, kv.second.view, nullptr);
        if (kv.second.image != VK_NULL_HANDLE) vk_.destroyImage(device_, kv.second.image, nullptr);
        if (kv.second.memory) freeSlice(kv.second.memory);
      }
      textures_.clear();

      if (fallbackTex_.view != VK_NULL_HANDLE) vk_.destroyImageView(device_, fallbackTex_.view, nullptr);
      if (fallbackTex_.image != VK_NULL_HANDLE) vk_.destroyImage(device_, fallbackTex_.image, nullptr);
      if (fallbackTex_.memory) freeSlice(fallbackTex_.memory);
      fallbackTex_ = TextureResource{};

      for (auto &kv : shaders_) {
        if (kv.second.module != VK_NULL_HANDLE) vk_.destroyShaderModule(device_, kv.second.module, nullptr);
      }
      shaders_.clear();
      for (auto &kv : programs_)
        releaseProgram(kv.second);
      programs_.clear();
      uniforms_.clear();
      uniformNameToGroup_.clear();
      uniformGroupActive_.clear();
      vertexLayouts_.clear();
      rdVertexLayouts_.clear();
      offscreenFbs_.clear();

      destroySwapchainResources();

      for (auto &fs : frames_) {
        if (fs.uboBuffer != VK_NULL_HANDLE) vk_.destroyBuffer(device_, fs.uboBuffer, nullptr);
        if (fs.uboMemory) freeSlice(fs.uboMemory);
        if (fs.descPool != VK_NULL_HANDLE) vk_.destroyDescriptorPool(device_, fs.descPool, nullptr);
        if (fs.timer) vk_.destroyQueryPool(device_, fs.timer, nullptr);
        if (fs.inFlight != VK_NULL_HANDLE) vk_.destroyFence(device_, fs.inFlight, nullptr);
        if (fs.imageAvailable != VK_NULL_HANDLE) vk_.destroySemaphore(device_, fs.imageAvailable, nullptr);
        fs = FrameSync{};
      }

      for (auto &kv : samplers_)
        vk_.destroySampler(device_, kv.second, nullptr);
      samplers_.clear();
      samplerFastCount_ = 0;
      if (defaultSampler_ != VK_NULL_HANDLE) {
        vk_.destroySampler(device_, defaultSampler_, nullptr);
        defaultSampler_ = VK_NULL_HANDLE;
      }
      if (pipelineCache_ != VK_NULL_HANDLE) {
        vk_.destroyPipelineCache(device_, pipelineCache_, nullptr);
        pipelineCache_ = VK_NULL_HANDLE;
      }
      if (commandPool_ != VK_NULL_HANDLE) {
        vk_.destroyCommandPool(device_, commandPool_, nullptr);
        commandPool_ = VK_NULL_HANDLE;
      }

      for (const auto &b : memoryBlocks_) vk_.freeMemory(device_, b->memory, nullptr);
      memoryBlocks_.clear();
      memoryAllocations_ = 0;
      vk_.destroyDevice(device_, nullptr);
      device_ = VK_NULL_HANDLE;
    }

    if (instance_ != VK_NULL_HANDLE) {
      if (surface_ != VK_NULL_HANDLE && vk_.destroySurfaceKHR) {
        vk_.destroySurfaceKHR(instance_, surface_, nullptr);
        surface_ = VK_NULL_HANDLE;
      }
      if (vk_.destroyInstance) {
        vk_.destroyInstance(instance_, nullptr);
      }
      instance_ = VK_NULL_HANDLE;
    }

    if (window_) {
      ANativeWindow_release(window_);
      window_ = nullptr;
    }

    if (vk_.lib) {
      dlclose(vk_.lib);
      vk_.lib = nullptr;
    }
    magic_ = 0;
  }

  uint64_t magic_ = kMagic;
  WyvernCaps caps_{};
  WyvernDeviceInfo deviceInfo_{};
  VkDispatch vk_{};

  ANativeWindow *window_ = nullptr;
  VkInstance instance_ = VK_NULL_HANDLE;
  VkSurfaceKHR surface_ = VK_NULL_HANDLE;
  VkFormatFeatureFlags formatBits_[93][2]{};
  VkPhysicalDeviceLimits limits_{};
  bool biasClamp_ = false;
  bool cubeArrays_ = false;
  VkSampleCountFlags colorSamples_ = 0;
  VkPhysicalDevice physicalDevice_ = VK_NULL_HANDLE;
  VkPhysicalDeviceMemoryProperties memProps_{};
  VkDevice device_ = VK_NULL_HANDLE;
  uint32_t graphicsFamily_ = UINT32_MAX;
  uint32_t computeFamily_ = UINT32_MAX;
  uint32_t presentFamily_ = UINT32_MAX;
  VkQueue graphicsQueue_ = VK_NULL_HANDLE;
  VkQueue presentQueue_ = VK_NULL_HANDLE;

  VkCommandPool commandPool_ = VK_NULL_HANDLE;
  VkPipelineCache pipelineCache_ = VK_NULL_HANDLE;
  std::array<FrameSync, kMaxFramesInFlight> frames_{};
  uint32_t frameIndex_ = 0;

  VkSwapchainKHR swapchain_ = VK_NULL_HANDLE;
  VkSurfaceTransformFlagBitsKHR swapchainTransform_{};
  VkSurfaceTransformFlagBitsKHR swapchainPreTransform_ = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
  SurfaceRotation swapchainRotation_ = SurfaceRotation::Identity;
  bool swapchainTransferSrc_ = false;
  VkFormat swapchainFormat_ = VK_FORMAT_UNDEFINED;
  VkExtent2D swapchainExtent_{0, 0};
  VkExtent2D logicalExtent_{0, 0};
  uint32_t lastSwapchainImage_ = 0;
  bool lastSwapchainImageValid_ = false;
  std::unordered_set<std::string> unresolvedUniforms_;
  VkSurfaceTransformFlagBitsKHR createdSurfaceTransform_{};
  VkExtent2D createdSurfaceExtent_{0, 0};
  std::vector<VkImage> swapchainImages_;
  std::vector<VkImageView> swapchainViews_;
  VkFormat depthFormat_ = VK_FORMAT_UNDEFINED;
  VkImage depthImage_ = VK_NULL_HANDLE;
  VkDeviceMemory depthMemory_ = VK_NULL_HANDLE;
  VkImageView depthView_ = VK_NULL_HANDLE;
  bool canScale_ = false;
  bool sceneBlit_ = false;  // render scale has been used, so the swapchain takes blits
  VkRenderPass resumePass_ = VK_NULL_HANDLE;
  VkRenderPass renderPass_ = VK_NULL_HANDLE;
  std::unordered_map<uint32_t, VkRenderPass> swapchainPassVariants_;
  std::vector<VkFramebuffer> framebuffers_;
  bool anyVshSamplesTexture_ = false;
  GpuQuirks quirks_;
  bool anyComputeCreated_ = false;

  struct PassPlan {
    uint16_t fbh = 0xfffeu;
    uint16_t depthTex = 0xffffu;
    uint8_t colorCount = 0;
    uint8_t fullClearColorMask = 0;
    bool fullClearDepth = false;
    bool fullClearStencil = false;
    bool seenFullDepthClear = false;
    bool seenFullStencilClear = false;
    bool isFirstBbPass = false;
    bool isLastBbPass = false;
    bool readsDepth = false;
    bool writesDepth = false;
    bool readsStencil = false;
    bool writesStencil = false;
    uint8_t msDiscardMask = 0;
    uint8_t depthLoad = 0;
    uint8_t depthStore = 0;
    uint8_t stencilLoad = 0;
    uint8_t stencilStore = 0;
  };
  struct DepthTexEvent {
    uint32_t point = 0;
    uint16_t tex = 0xffffu;
    bool isOutsidePass = false;
    bool isBlit = false;
    bool isBlitDst = false;
  };
  std::vector<PassPlan> passPlans_;
  std::vector<DepthTexEvent> depthTexEvents_;

  float clearColor_[4] = {0.06f, 0.09f, 0.14f, 1.0f};
  bool deviceRemoved_ = false;
  bool surfaceExtsEnabled_ = false;
  bool swapchainExtEnabled_ = false;
  bool srgb_ = false;
  WyvernDrawStats drawStats_{};
  uint64_t nextSerial_ = 1, completedSerial_ = 0;
  std::vector<VkDescriptorImageInfo> descriptorImages_;
  std::vector<VkDescriptorBufferInfo> descriptorBuffers_;
  std::vector<VkWriteDescriptorSet> descriptorWrites_;
  std::vector<TextureResource *> dispatchStorage_;
  std::vector<uint8_t> uboPackScratch_;  // L1-resident staging buffer for UBO packing
  uint64_t uniformTableVersion_ = 1;
  uint64_t uniformWriteSeq_ = 1;
  uint32_t currentViewSeq_ = 0;
  uint64_t descriptorEpoch_ = 1;
  BufferResource stagingRing_{};
  VkDeviceSize stagingWrite_ = 0;
  std::deque<StagingSlice> stagingSlices_;
  std::vector<BufferAllocation> pendingOverflowStaging_;
  VkDeviceSize pendingOverflowBytes_ = 0;
  std::vector<PendingImageOp> pendingImageOps_;
  std::vector<PendingBufferCopy> pendingBufferCopies_;
  uint64_t bufferCopyEpoch_ = 1;  // bumped whenever the queued copies are recorded
  std::vector<RetiredItem> retiredItems_;
  bool lastPipeValid_ = false;
  PipelineKey lastPipeKey_{};
  VkPipeline lastPipe_ = VK_NULL_HANDLE;
  std::vector<FastPipeSlot> fastPipeByProgram_;
  bool pendingPresent_ = false;
  uint32_t pendingImageIndex_ = 0;
  std::vector<VkSemaphore> renderFinished_; // Present waits complete on image reacquisition.
  double timestampPeriod_ = 0;
  uint64_t timestampMask_ = 0;
  VkDeviceSize minUboAlign_ = 64;

  std::string pipelineCachePath_;
  std::mutex cacheSaveMutex_;
  std::thread cacheSaver_;
  std::atomic<bool> cacheSaveBusy_{false};
  std::atomic<uint32_t> pipelinesSinceSave_{0};
  std::chrono::steady_clock::time_point lastCacheSave_ = std::chrono::steady_clock::now();

  std::unordered_map<uint32_t, VkSampler> samplers_;
  uint32_t samplerFastKeys_[8]{};
  VkSampler samplerFastVals_[8]{};
  uint32_t samplerFastCount_ = 0;
  VkSampler defaultSampler_ = VK_NULL_HANDLE;
  TextureResource fallbackTex_{};
  static constexpr VkDeviceSize kHostBlockBytes = 8u << 20, kImageBlockBytes = 16u << 20;
  std::vector<std::unique_ptr<MemoryBlock>> memoryBlocks_;
  uint32_t memoryAllocations_ = 0;

  ShaderDiskCache shaderCache_{};
  FlatHandleTable<ShaderResource> shaders_;
  FlatHandleTable<ProgramResource> programs_;
  FlatHandleTable<BufferResource> indexBuffers_;
  FlatHandleTable<BufferResource> vertexBuffers_;
  FlatHandleTable<BufferResource> storageBuffers_;
  FlatHandleTable<TextureResource> textures_;
  bool pinkLogged_ = false;
  std::unordered_map<uint16_t, OffscreenFbResource> offscreenFbs_;
  FlatHandleTable<UniformResource> uniforms_;
  std::unordered_map<std::string, uint32_t> uniformNameToGroup_;
  std::vector<uint16_t> uniformGroupActive_;
  std::unordered_map<uint16_t, bgfx::VertexLayout> vertexLayouts_;
  FlatHandleTable<WyvernRdVertexLayout> rdVertexLayouts_;
  std::unordered_map<PipelineKey, VkPipeline, PipelineKeyHash> pipelines_;
  std::string pipelineWhy_;
  std::unordered_set<uint16_t> pipelineLogged_;
  std::unordered_set<uint16_t> failedShaders_;
  std::unordered_set<uint16_t> failedPrograms_;
  std::unordered_set<uint64_t> shaderErrorLogged_;
  std::unordered_set<uint64_t> programErrorLogged_;
  std::unordered_map<int, bool> vertexFormatOk_;
  std::unordered_map<int, VkFormatFeatureFlags> optimalFeatureCache_;
  BufferResource zeroVertex_;  // binding 5, stride 0: GL-style constant 0 for attributes the layout lacks
  bool surfaceLostActive_ = false;
  uint32_t surfaceLostAttempts_ = 0;
  std::chrono::steady_clock::time_point surfaceLostNextRetry_{};
  std::string surfaceLostDetail_;
};

RendererContextVK *asWyvern(bgfx::RendererContextI *ctx) {
  if (!ctx) return nullptr;
  auto *vkCtx = static_cast<RendererContextVK *>(ctx);
  return vkCtx->isWyvernInstance() ? vkCtx : nullptr;
}

const RendererContextVK *asWyvern(const bgfx::RendererContextI *ctx) {
  if (!ctx) return nullptr;
  const auto *vkCtx = static_cast<const RendererContextVK *>(ctx);
  return vkCtx->isWyvernInstance() ? vkCtx : nullptr;
}

}  // namespace
}  // namespace wyvern::vk

bgfx::RendererContextI *wyvern_vk_create(ANativeWindow *window, const WyvernCaps *caps) {
  wyvern::vk::gLastError.clear();
  WyvernCaps attempt = caps ? *caps : WyvernCaps{};
  const uint8_t startTier = std::max<uint8_t>(1u, static_cast<uint8_t>(attempt.maxTier));
  for (uint8_t t = startTier; t >= 1u; --t) {
    attempt.maxTier = static_cast<wyvern::vk::WyvernTier>(t);
    auto *ctx = new wyvern::vk::RendererContextVK();
    if (ctx->init(window, &attempt)) {
      return ctx;
    }
    delete ctx;
    if (t > 1u) {
      wyvern::vk::logInfo("Vulkan init failed at " +
                          std::string(wyvern::vk::wyvernTierName(attempt.maxTier)) +
                          " (" + wyvern::vk::gLastError + "); dropping tier");
    }
  }
  return nullptr;
}

void wyvern_vk_destroy(bgfx::RendererContextI *ctx) {
  delete ctx;
}

const char *wyvern_vk_last_error() {
  return wyvern::vk::gLastError.c_str();
}

bool wyvern_vk_get_device_info(const bgfx::RendererContextI *ctx, WyvernDeviceInfo *outInfo) {
  if (!outInfo) return false;
  const auto *vkCtx = wyvern::vk::asWyvern(ctx);
  if (!vkCtx) return false;
  vkCtx->getDeviceInfo(*outInfo);
  return true;
}

bool wyvern_vk_get_active_caps(const bgfx::RendererContextI *ctx, WyvernCaps *outCaps) {
  if (!outCaps) return false;
  const auto *vkCtx = wyvern::vk::asWyvern(ctx);
  if (!vkCtx) return false;
  vkCtx->getActiveCaps(*outCaps);
  return true;
}

bool wyvern_vk_recreate_swapchain(bgfx::RendererContextI *ctx, ANativeWindow *newWindow, uint32_t width, uint32_t height) {
  auto *vkCtx = wyvern::vk::asWyvern(ctx);
  if (!vkCtx) return false;
  return vkCtx->recreateSwapchain(newWindow, width, height);
}

bool wyvern_vk_suspend(bgfx::RendererContextI *ctx) {
  auto *vkCtx = wyvern::vk::asWyvern(ctx);
  if (!vkCtx) return false;
  return vkCtx->suspend();
}

ANativeWindow *wyvern_vk_window(const bgfx::RendererContextI *ctx) {
  const auto *vkCtx = wyvern::vk::asWyvern(ctx);
  return vkCtx ? vkCtx->window() : nullptr;
}

bool wyvern_vk_has_swapchain(const bgfx::RendererContextI *ctx) {
  const auto *vkCtx = wyvern::vk::asWyvern(ctx);
  return vkCtx && vkCtx->hasSwapchain();
}

bool wyvern_vk_is_recovering_surface(const bgfx::RendererContextI *ctx) {
  const auto *vkCtx = wyvern::vk::asWyvern(ctx);
  return vkCtx && vkCtx->isRecoveringSurface();
}

bool wyvern_vk_clear_and_present(bgfx::RendererContextI *ctx, float r, float g, float b, float a) {
  auto *vkCtx = wyvern::vk::asWyvern(ctx);
  if (!vkCtx) return false;
  return vkCtx->clearAndPresent(r, g, b, a);
}

bool wyvern_vk_submit_views(bgfx::RendererContextI *ctx,
                            const WyvernViewPass *views,
                            uint32_t numViews,
                            bool clearOnly,
                            const float fallbackClearRgba[4],
                            uint32_t *outDrawsExecuted, uint32_t sceneWidth, uint32_t sceneHeight) {
  auto *vkCtx = wyvern::vk::asWyvern(ctx);
  if (!vkCtx) return false;
  return vkCtx->submitViews(views, numViews, clearOnly, fallbackClearRgba, outDrawsExecuted, sceneWidth, sceneHeight);
}

bool wyvern_vk_present(bgfx::RendererContextI *ctx, bool *presented) {
  auto *vkCtx = wyvern::vk::asWyvern(ctx);
  if (!vkCtx) return false;
  return vkCtx->present(presented);
}

bool wyvern_vk_read_swapchain(bgfx::RendererContextI *ctx,
                              void *outRgba,
                              uint32_t maxBytes,
                              uint32_t *outWidth,
                              uint32_t *outHeight,
                              bool unrotate) {
  auto *vkCtx = wyvern::vk::asWyvern(ctx);
  if (!vkCtx) return false;
  return vkCtx->readSwapchain(outRgba, maxBytes, outWidth, outHeight, unrotate);
}

bool wyvern_vk_upload_transient(bgfx::RendererContextI *ctx, bool index, uint16_t handle,
                                const void *data, uint32_t bytes) {
  auto *vkCtx = wyvern::vk::asWyvern(ctx);
  return vkCtx && vkCtx->uploadTransient(index, handle, data, bytes);
}

void wyvern_vk_create_storage_buffer(bgfx::RendererContextI *ctx, uint16_t handle, uint32_t size, uint32_t stride, uint16_t flags) {
  auto *vkCtx = wyvern::vk::asWyvern(ctx);
  if (vkCtx) vkCtx->createStorageBuffer(handle, size, stride, flags);
}

void wyvern_vk_update_storage_buffer(bgfx::RendererContextI *ctx, uint16_t handle, uint32_t offset, const void *data, uint32_t size) {
  auto *vkCtx = wyvern::vk::asWyvern(ctx);
  if (vkCtx) vkCtx->updateStorageBuffer(handle, offset, data, size);
}

void wyvern_vk_destroy_storage_buffer(bgfx::RendererContextI *ctx, uint16_t handle) {
  auto *vkCtx = wyvern::vk::asWyvern(ctx);
  if (vkCtx) vkCtx->destroyStorageBuffer(handle);
}

void wyvern_vk_register_rd_vertex_layout(bgfx::RendererContextI *ctx, uint16_t handle, const WyvernRdVertexLayout &layout) {
  auto *vkCtx = wyvern::vk::asWyvern(ctx);
  if (vkCtx) vkCtx->registerRdVertexLayout(handle, layout);
}

WyvernDrawStats wyvern_vk_take_draw_stats(bgfx::RendererContextI *ctx) {
  auto *vkCtx = wyvern::vk::asWyvern(ctx);
  return vkCtx ? vkCtx->takeDrawStats() : WyvernDrawStats{};
}

bool wyvern_vk_get_shader_cache_stats(const bgfx::RendererContextI *ctx, wyvern::vk::ShaderCacheStats *outStats) {
  if (!outStats) return false;
  const auto *vkCtx = wyvern::vk::asWyvern(ctx);
  if (!vkCtx) return false;
  *outStats = vkCtx->getShaderCacheStats();
  return true;
}

bool wyvern_vk_has_shader(const bgfx::RendererContextI *ctx, bgfx::ShaderHandle handle) {
  const auto *vkCtx = wyvern::vk::asWyvern(ctx);
  return vkCtx && vkCtx->hasShader(handle);
}

bool wyvern_vk_has_program(const bgfx::RendererContextI *ctx, bgfx::ProgramHandle handle) {
  const auto *vkCtx = wyvern::vk::asWyvern(ctx);
  return vkCtx && vkCtx->hasProgram(handle);
}

bool wyvern_vk_has_buffer(const bgfx::RendererContextI *ctx, bgfx::Handle handle) {
  const auto *vkCtx = wyvern::vk::asWyvern(ctx);
  return vkCtx && vkCtx->hasBuffer(handle);
}

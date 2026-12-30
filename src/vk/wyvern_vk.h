#pragma once
#include "blit.h"

#include <bgfx/renderer_context_i.h>
#include "device_policy.h"
#include "shader_cache.h"

#include <cstdint>
#include <string>

struct ANativeWindow;

struct WyvernOverlayRect {
  int32_t x = 0;
  int32_t y = 0;
  int32_t w = 0;
  int32_t h = 0;
};

struct WyvernCaps {
  void (*gpuTime)(int64_t ns, bool estimated) = nullptr;
  uintptr_t decoderContext = 0;
  bool (*decodeRgba)(uintptr_t, unsigned, const uint8_t *, size_t, unsigned, unsigned, uint8_t *) = nullptr;
  void *windowProviderContext = nullptr;
  ANativeWindow *(*readNativeWindow)(void *ctx) = nullptr;
  void (*onSurfaceRecovered)(void *ctx, uint32_t attempt) = nullptr;
  uint32_t (*fpsOverlay)(uint32_t surfW, uint32_t surfH, WyvernOverlayRect *outBackingBox,
                         WyvernOverlayRect *outSegments, uint32_t maxSegments) = nullptr;
  uint32_t width = 0;               // 0 = query ANativeWindow / surface extent (or 0 in headless mode)
  uint32_t height = 0;
  uint32_t minApiVersion = 0;       // 0 = default Vulkan 1.1.0 (VK_MAKE_API_VERSION(0, 1, 1, 0))
  bool enableValidation = false;    // request VK_LAYER_KHRONOS_validation if installed
  bool vsync = true;                // true -> FIFO (guaranteed in Vulkan 1.1), false -> prefer MAILBOX/IMMEDIATE
  const char *shaderCacheDir = nullptr;  // optional persistent directory for compiled SPIR-V & pipeline cache
  // Capability tier ceiling & Android surface lifecycle options.
  wyvern::vk::WyvernTier maxTier = wyvern::vk::WyvernTier::Tier3_Vk13;
  bool allowLateSurface = false;    // enable surface+swapchain exts even when initial window == nullptr
  bool bottomLeftRenderTargets = false;  // GLES adapter samples FBO row zero at the bottom.
  bool disableMsaa = true;          // cheap path for Tier 1 mobile GPUs (no MSAA resolve pass)
  bool forceArmQuirks = false;      // tests: apply the old-Mali driver workarounds on any GPU
  // Active negotiated tier & feature flags (populated by wyvern_vk_get_active_caps).
  wyvern::vk::WyvernTier activeTier = wyvern::vk::WyvernTier::None;
  bool useClassicRenderPass = true;
  bool usePipelineCache = true;
  bool useTimelineSemaphore = false;
  bool useDescriptorIndexing = false;
  bool useImagelessFramebuffer = false;
  bool useDynamicRendering = false;
  bool useSynchronization2 = false;
  bool usePushDescriptor = false;
  bool useExtendedDynamicState = false;
};

struct WyvernDeviceInfo {
  bool independentBlend = false;
  bool compute = false;
  uint16_t textureCaps[93]{};
  char deviceName[256] = {};
  uint32_t vendorId = 0;
  uint32_t deviceId = 0;
  uint32_t apiVersion = 0;
  uint32_t driverVersion = 0;
  uint32_t loaderApiVersion = 0;
  uint32_t graphicsQueueFamily = UINT32_MAX;
  uint32_t computeQueueFamily = UINT32_MAX;
  uint32_t presentQueueFamily = UINT32_MAX;
  bool headless = true;
  wyvern::vk::WyvernTier activeTier = wyvern::vk::WyvernTier::None;
  // Physical limits useful for populating bgfx::g_caps.
  uint32_t maxImageDimension2D = 4096;
  uint32_t maxFramebufferColorAttachments = 4;
  // Optional extensions detected on the physical device (never required on Vulkan 1.1 baseline).
  bool hasPushDescriptor = false;
  bool hasDynamicRendering = false;
  bool hasSynchronization2 = false;
  bool hasDepthClipControl = false;
  bool hasTimelineSemaphore = false;
  bool hasDescriptorIndexing = false;
  bool hasImagelessFramebuffer = false;
  bool hasExtendedDynamicState = false;
  // Active swapchain state (0 when headless). swapchainWidth/Height are logical orientation.
  uint32_t swapchainWidth = 0;
  uint32_t swapchainHeight = 0;
  uint32_t swapchainPhysicalWidth = 0;
  uint32_t swapchainPhysicalHeight = 0;
  uint32_t swapchainPreTransform = 0;
  uint32_t swapchainImageCount = 0;
  uint32_t swapchainFormat = 0;
  uint32_t swapchainPresentMode = 0;
  char driverId[128] = {};
};

// Structured RenderDragon vertex layout descriptor (19 attributes, 7 AttribTypes) for M4 pipelines.
struct WyvernRdVertexLayout {
  uint32_t hash = 0;
  uint16_t stride = 0;
  uint16_t offset[19] = {};
  uint16_t attributes[19] = {};
};

struct WyvernDrawStream {
  uint32_t startVertex = 0;
  uint16_t vertexBuffer = 0xffffu;
  uint16_t layoutHandle = 0xffffu;
};

struct WyvernDrawBinding {
  uint8_t stage = 0;
  uint8_t type = 0;       // matches wyvern::abi::rd_1_26_70::BindingType
  uint16_t handle = 0xffffu;
  uint32_t flags = 0;
  uint32_t stageBitmask = 0;
  uint8_t format = 0, access = 0, mip = 0;
};

struct WyvernDrawCall {
  uint16_t program = 0xffffu;
  const void *uniformStream = nullptr;
  uint32_t uniformBegin = 0, uniformEnd = 0;
  void (*applyUniforms)(bgfx::RendererContextI *, const WyvernDrawCall &) = nullptr;
  bool compute = false;
  uint32_t groups[3]{};
  uint16_t indirectBuffer = 0xffff, startIndirect = 0, numIndirect = 0;
  uint16_t instanceBuffer = 0xffff, instanceStride = 0;
  uint32_t instanceOffset = 0;
  int32_t depthBias = 0;
  float biasSlope = 0, biasClamp = 0;
  uint64_t stateFlags = 0;
  uint64_t stencil = 0;
  uint32_t rgba = 0;
  uint16_t scissor[4] = {};
  bool hasScissor = false;
  float model[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
  uint32_t startIndex = 0;
  uint32_t numIndices = 0;
  uint32_t indexSize = 2;      // 2 (UINT16) or 4 (UINT32)
  uint32_t numVertices = 0;
  uint32_t numInstances = 1;
  uint16_t indexBuffer = 0xffffu;
  uint8_t streamMask = 0;
  WyvernDrawStream streams[4] = {};
  const WyvernDrawBinding *bindings = nullptr;
  uint32_t numBindings = 0;
};

struct WyvernViewPass {
  bool srgbBackbuffer = false;
  uint16_t viewId = 0;
  const WyvernBlit *blits = nullptr;
  uint32_t numBlits = 0;
  uint16_t fbh = 0xffffu;
  uint16_t rect[4] = {};       // x, y, width, height
  uint16_t scissor[4]{};
  uint8_t clearMask = 0xff;
  float palette[8][4]{};
  uint16_t clearFlags = 0;     // bit0=color, bit1=depth, bit2=stencil
  float clearColor[4] = {0.06f, 0.09f, 0.14f, 1.0f};
  float clearDepth = 1.0f;
  uint8_t clearStencil = 0;
  float viewMat[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
  float projMat[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
  const WyvernDrawCall *draws = nullptr;
  uint32_t numDraws = 0;
};

// Creates a standalone Wyvern Vulkan 1.1 backend implementing upstream bgfx::RendererContextI.
// - Automatically negotiates capability tier (Tier 3 -> Tier 2 -> Tier 1) and steps down on init failure.
// - Passing a non-null `window` creates a VkSurfaceKHR + VkSwapchainKHR + render pass ready for clear/present.
// - Passing `window == nullptr` creates a headless Vulkan 1.1 instance + device (or late-surface capable if caps->allowLateSurface).
// - Returns nullptr on failure; call `wyvern_vk_last_error()` for the detailed failure reason.
bgfx::RendererContextI *wyvern_vk_create(ANativeWindow *window, const WyvernCaps *caps);

// Destroys a renderer context returned by `wyvern_vk_create`.
void wyvern_vk_destroy(bgfx::RendererContextI *ctx);

// Returns the last human-readable error message from `wyvern_vk_create` or swapchain/shader operations.
const char *wyvern_vk_last_error();

// Inspects negotiated Vulkan device capabilities and swapchain metadata.
bool wyvern_vk_get_device_info(const bgfx::RendererContextI *ctx, WyvernDeviceInfo *outInfo);

// Inspects the negotiated WyvernCaps tier and active feature flags.
bool wyvern_vk_get_active_caps(const bgfx::RendererContextI *ctx, WyvernCaps *outCaps);

// Recreates the Android surface/swapchain (e.g. after resize, rotation, resume, or VK_ERROR_OUT_OF_DATE_KHR).
// If `newWindow` is null, keeps the existing ANativeWindow*.
bool wyvern_vk_recreate_swapchain(bgfx::RendererContextI *ctx,
                                  ANativeWindow *newWindow,
                                  uint32_t width,
                                  uint32_t height);

// Tears down the active swapchain/surface cleanly on Android suspend without destroying the VkDevice.
bool wyvern_vk_suspend(bgfx::RendererContextI *ctx);

// Borrowed reference, valid on the render thread until the next window change.
ANativeWindow *wyvern_vk_window(const bgfx::RendererContextI *ctx);

// Returns true if the backend currently owns an active VkSwapchainKHR.
bool wyvern_vk_has_swapchain(const bgfx::RendererContextI *ctx);

// Returns true while the backend is pacing VK_ERROR_SURFACE_LOST_KHR recovery retries.
bool wyvern_vk_is_recovering_surface(const bgfx::RendererContextI *ctx);

// Acquires the next swapchain image, clears it via a Vulkan 1.1 VkRenderPass to (r,g,b,a), and presents it.
// Automatically recreates the swapchain if the driver reports OUT_OF_DATE or SUBOPTIMAL.
bool wyvern_vk_clear_and_present(bgfx::RendererContextI *ctx, float r, float g, float b, float a);

// Records and submits one frame's views/draws into the next swapchain image (or clears only if clearOnly == true).
// Call wyvern_vk_present(ctx) from flip() to present the submitted swapchain image.
bool wyvern_vk_submit_views(bgfx::RendererContextI *ctx,
                            const WyvernViewPass *views,
                            uint32_t numViews,
                            bool clearOnly,
                            const float fallbackClearRgba[4],
                            uint32_t *outDrawsExecuted = nullptr,
                            uint32_t sceneWidth = 0, uint32_t sceneHeight = 0);

// A skipped or retired frame is not an error. Only a queued image sets presented.
bool wyvern_vk_present(bgfx::RendererContextI *ctx, bool *presented = nullptr);

// Reads back the last rendered swapchain image as tightly packed RGBA8 pixels.
// When unrotate is true, returns pixels in logical orientation; when false, raw physical pixels.
bool wyvern_vk_read_swapchain(bgfx::RendererContextI *ctx,
                              void *outRgba,
                              uint32_t maxBytes,
                              uint32_t *outWidth,
                              uint32_t *outHeight,
                              bool unrotate = true);

// Replace the active prefix of a transient buffer. Unwritten bytes are discarded.
bool wyvern_vk_upload_transient(bgfx::RendererContextI *ctx, bool index, uint16_t handle,
                                const void *data, uint32_t bytes);

// RenderDragon fork extensions: storage buffers (slots 37-39) and 19-attrib vertex layout registration.
void wyvern_vk_create_storage_buffer(bgfx::RendererContextI *ctx, uint16_t handle, uint32_t size, uint32_t stride, uint16_t flags);
void wyvern_vk_update_storage_buffer(bgfx::RendererContextI *ctx, uint16_t handle, uint32_t offset, const void *data, uint32_t size);
void wyvern_vk_destroy_storage_buffer(bgfx::RendererContextI *ctx, uint16_t handle);
void wyvern_vk_register_rd_vertex_layout(bgfx::RendererContextI *ctx, uint16_t handle, const WyvernRdVertexLayout &layout);

// Interval counts. Pipeline failures are a subset of rejected draws.
struct WyvernDrawStats {
  uint32_t empty = 0, clipped = 0, pipeline = 0, rejected = 0;
  uint32_t pink = 0; // texture reads of the game's own magenta "missing texture" placeholder
  uint32_t renderPasses = 0, passesMerged = 0;
  uint32_t syncWaits = 0, stagingUploads = 0, deferredDestroys = 0;
  uint32_t descCacheHits = 0, bindSkips = 0;
  uint32_t bufWaits = 0, bufStaged = 0;  // GPU waits in buffer updates / updates staged instead
  int64_t fenceNs = 0, acquireNs = 0, presentNs = 0, pipeNs = 0;  // time blocked in / spent on each
  uint32_t pipesBuilt = 0;
  uint32_t memAllocs = 0, memAllocLimit = 0;  // live VkDeviceMemory objects / the driver's cap
};
WyvernDrawStats wyvern_vk_take_draw_stats(bgfx::RendererContextI *ctx);

// Returns disk shader cache telemetry (hits, misses, stores, corrupt drops).
bool wyvern_vk_get_shader_cache_stats(const bgfx::RendererContextI *ctx, wyvern::vk::ShaderCacheStats *outStats);

// Query helpers for tests/diagnostics (verifying VkShaderModule / program registration).
bool wyvern_vk_has_shader(const bgfx::RendererContextI *ctx, bgfx::ShaderHandle handle);
bool wyvern_vk_has_program(const bgfx::RendererContextI *ctx, bgfx::ProgramHandle handle);
bool wyvern_vk_has_buffer(const bgfx::RendererContextI *ctx, bgfx::Handle handle);

# RenderDragon 1.26.70.3 — 14 Fork-Only Vtable Slots in Wyvern Vulkan Adapter

Every slot of the 59-slot `RendererContextVtable` (`src/abi/rd_1_26_70.h`) is implemented in `src/adapter/vk_adapter.cpp`.
The 14 Mojang-only slots beyond upstream 2020 bgfx's 45-slot `RendererContextI` are handled as follows:

| Slot | Offset | Name | Adapter Behaviour (`src/adapter/vk_adapter.cpp`) | Rationale |
|---:|---:|---|---|---|
| `3` | `+0x018` | `getShaderVersion` | Returns `310` | Android `.material.bin` bundles GLSL ES 310 (`VSH\x05`/`FSH\x05`) shaders; returning `310` keeps RenderDragon feeding GLSL ES 310 blobs to `src/vk/shader_compiler.cpp`. |
| `4` | `+0x020` | `getMaxShaderVersion` | Returns `310` | Matches slot 3 (GL & Noop both tail-call slot 3). |
| `8` | `+0x040` | `preDeviceCheck` | Checks `g_platformData.nwh` (`0x143c9528`) and attaches/recreates swapchain if late `ANativeWindow*` arrived | Called right before `isDeviceRemoved` in `Context::renderFrame`; ensures late Android surfaces attach before submission. |
| `9` | `+0x048` | `suspendContext` | Marks adapter suspended, calls `wyvern_vk_suspend()` (`vkDeviceWaitIdle`, destroys swapchain & `VkSurfaceKHR`, releases `ANativeWindow*`) | Handles Android app backgrounding / surface destruction without tearing down `VkDevice` or compiled shaders. |
| `10` | `+0x050` | `resumeContext` | Clears suspended flag, re-reads `g_platformData.nwh`, recreates Android `VkSurfaceKHR` + `VkSwapchainKHR` | Clean Android app resume back to active rendering. |
| `36` | `+0x120` | `createTextureFromExternal` | Records external handle metadata in `ResourceTable` + `overrideInternal`; safe placeholder on Vulkan | Deferred external GL/OES texture IDs are not Vulkan images; tracking prevents handle misses while avoiding UB. |
| `37` | `+0x128` | `createStorageBuffer` | Allocates host-visible `VK_BUFFER_USAGE_STORAGE_BUFFER_BIT` `VkBuffer` via `wyvern_vk_create_storage_buffer()` | Full SSBO allocation parity on Vulkan 1.1. |
| `38` | `+0x130` | `updateStorageBuffer` | Uploads bytes into mapped Vulkan SSBO via `wyvern_vk_update_storage_buffer()` | Full SSBO update parity on Vulkan 1.1. |
| `39` | `+0x138` | `destroyStorageBuffer` | Frees `VkBuffer` + `VkDeviceMemory` via `wyvern_vk_destroy_storage_buffer()` | Clean SSBO teardown. |
| `54` | `+0x1b0` | `postFlipFlush` | Emits 1 Hz Vulkan telemetry line (`vk-stats`) and flushes `wyvern.log` | Gated by `reset & 0x800000` in `renderFrame`; lightweight sync/telemetry hook. |
| `55` | `+0x1b8` | `copyOrSkinVertexBuffer` | Safe documented no-op (logs once if ever invoked) | Unused base `ret` on Android GLES; RTX/compute skinning path is absent on mobile. |
| `56` | `+0x1c0` | `createBottomLevelAS` | Safe documented no-op (logs once if ever invoked) | RTX raytracing BLAS; unsupported on Vulkan 1.1 mobile baseline. |
| `57` | `+0x1c8` | `createOrUpdateTopLevelAS` | Safe documented no-op (logs once if ever invoked) | RTX raytracing TLAS; unsupported on Vulkan 1.1 mobile baseline. |
| `58` | `+0x1d0` | `destroyAccelStruct` | Safe documented no-op (logs once if ever invoked) | RTX raytracing AS destroy; paired with slots 56–57. |

### Fork-Extended Upstream Slots Also Handled
- **Slot 2 (`getRendererType`)**: returns `RendererType::OpenGLES` (`7`) so RenderDragon supplies Android GLSL ES 310 shaders **and** `RendererShutdownEnd` (`0x135b3d0c`) calls `s_rendererCreator[7].destroy()` (our hooked `destroyDetour`).
- **Slot 27 (`createTexture`)**: translates 32-bit `flags` and ignores GL external aux pointer.
- **Slot 33 (`overrideInternal`)**: records fork's extra `bool externalOes` flag in `ResourceTable`.
- **Slot 47 (`updateUniform`)** & **Slot 48 (`setMarker`)**: skips fork's extra `void* cmdCtx` (`x1`) parameter before forwarding `(loc, data, size)` / `(marker, len)`.

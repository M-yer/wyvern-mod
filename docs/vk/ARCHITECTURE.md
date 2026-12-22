# Wyvern Vulkan 1.1 Backend Architecture (`src/vk/`)

## Design Goals
1. **Vulkan 1.1 baseline:** Runs on devices like ARM Mali-G57 MC2 (Vulkan 1.1.177, Android 13) where `VK_KHR_dynamic_rendering`, `VK_KHR_synchronization2`, `VK_KHR_push_descriptor`, and `VK_EXT_depth_clip_control` are absent. Optional extensions are detected and enabled only when advertised; never required.
2. **Dynamic `libvulkan.so` loading:** Uses `dlopen("libvulkan.so")` + `vkGetInstanceProcAddr` / `vkGetDeviceProcAddr` (matching upstream `vendor/bgfx/src/renderer_vk.cpp`), so missing Vulkan drivers or Vulkan 1.0 loaders fail cleanly with an explicit reason in `wyvern_vk_last_error()` and allow immediate fallback to stock GLES.
3. **Standalone CMake project (`src/vk/CMakeLists.txt`):** Independent of root `CMakeLists.txt` and other worktrees (`src/abi`, `src/proxy`). Produces:
   - `libwyvern_vk_shader.a` (host + Android): M3 bgfx shader blob parser, GLSL ES -> SPIR-V compiler, and disk cache.
   - `libwyvern_vk.a` (Android arm64-v8a): full standalone Vulkan 1.1 `bgfx::RendererContextI` backend.
   - `wyvern_vk_selftest` (Android arm64-v8a): headless self-test binary for `adb shell` verification on target phones.
   - `wyvern_vk_host_test` (host Linux): unit tests for shader blob parsing, GLSL ES 310 & 100 & compute compilation, disk caching, and Vulkan 1.1 device gate policy.

## Module Layout

| File | Role |
|---|---|
| `src/vk/wyvern_vk.h` | Public API: `wyvern_vk_create(ANativeWindow*, const WyvernCaps*)`, `wyvern_vk_destroy`, `wyvern_vk_last_error`, `wyvern_vk_get_device_info`, `wyvern_vk_recreate_swapchain`, `wyvern_vk_clear_and_present`, cache/resource queries. |
| `src/vk/wyvern_vk_backend.cpp` | `RendererContextVK : public bgfx::RendererContextI` implementing Vulkan 1.1 instance/device/queue creation, Android `ANativeWindow` surface + swapchain create/recreate (`compositeAlpha` fallback, `currentTransform`, classic `VkRenderPass` + depth attachment, `oldSwapchain` handoff), clear + present, headless mode, `VkShaderModule` + program + host-visible vertex/index `VkBuffer` lifecycle. |
| `src/vk/device_policy.h` | Pure C++ Vulkan 1.1 device eligibility & scoring policy (unit-tested on host and shared with Android backend). |
| `src/vk/shader_blob.{h,cpp}` | bgfx shader blob parser (`VSH`/`FSH` v5+, `CSH` v3+, up through v11) + SPIR-V vs GLSL ES payload detection + test blob builder. |
| `src/vk/shader_compiler.{h,cpp}` | Translates GLES to Vulkan GLSL 450 and compiles with glslang 15.1.0 to SPIR-V 1.3 for Vulkan 1.1. Loose uniforms use std140 at set zero, binding 0 for vertex/compute or 48 for fragment. Samplers start at 16 or 64. |
| `src/vk/shader_interface.h` | Links translated vertex outputs to fragment inputs by name and scalar/vector type. A program with missing or reordered inputs can use a private vertex module while sharing the original shader. |
| `src/vk/shader_cache.{h,cpp}` | Atomic persistent disk cache keyed by `(FNV-1a 64-bit blob hash, driver ID hash, schema version)` with header + payload checksum validation. |
| `src/vk/selftest/wyvern_vk_selftest.cpp` | Android arm64 headless self-test: creates Vulkan 1.1 instance/device without surface, compiles sample `VSH\x05`/`FSH\x05` GLSL ES 310 blobs to `VkShaderModule`s, tests warm disk cache hit, allocates vertex/index `VkBuffer`s, tears down cleanly. |
| `src/vk/tests/host_test.cpp` | Host Linux unit test suite. |

## Build Commands

```bash
# Host unit tests (Linux)
./src/vk/scripts/build_host_test.sh

# Android arm64-v8a static lib + selftest binary (NDK r28c)
NDK=/path/to/android-ndk-r28c \
  ./src/vk/scripts/build_android.sh
```

## 2026-12-15 draw path for RenderDragon 1.26.70.3

The versioned adapter supplies the sorted command stream to `submitViews`. It
replays uniform ranges at command time. Blit keys carry the original view in
bits 31–24 and the item in the low halfword (Frame::sort at 0x135ad324 and
GL::blit at 0x135cb004). Framebuffer attachment records use handle, mip, layer
at offsets 0, 2, 4 with a six-byte stride (0x135ca970–0x135caa44). The backend
owns the per-attachment image views and rebuilds them after texture resize.
Classic load/store passes return images to shader-read layout. Explicit
barriers protect updates, copies, mip generation and dispatch. Single-sample
depth targets preserve sampleable depth on Vulkan 1.1. Color-only MSAA uses
subpass resolves where supported. The swapchain has an initial clear pass
and a compatible load pass, with a present semaphore per acquired image.

Game texture IDs are defined by the bimg name and block tables at 0x138ff308
and 0x24b6f2e. The game has fourteen ASTC footprints. RGBA8 is 67, D24S8 is 87
and the two unknown sentinels are 34 and 84. Slot 27 takes 32-bit flags,
including 0x200000 for sRGB (0x135c7a68). The little-endian TEX header is
followed via its embedded Memory pointer. For unsupported compressed formats
the build-gated adapter uses imageDecodeToRgba8 at 0x74ba1c4 or ASTCDecompressToRGBA
at 0x7abde04. ASTC footprints 8x8, 10x5 and 10x6 differ in order between
the two libraries. Host tests inject a decoder to exercise selection,
padding and the RGBA upload without loading the Android binary.

The game contains a compute executor at 0x135ce71c. Whether ordinary Android
worlds dispatch is unknown. Compute requires a graphics queue that also
supports compute. SPIR-V reflection remaps single descriptors in set zero
before module creation, including on cache hits. RenderBind selects storage
images by mip and SSBOs by the index, vertex or storage handle namespace.
Indirect commands use a 32-byte stride. The GLSL vertex wrapper converts
homogeneous depth. Window targets use negative viewport height. Both
supported GL factories advertise a bottom-left origin, so the adapter
renders offscreen textures with positive viewport height, reversed winding
and mirrored clear and scissor rectangles. Shader cache schema v4 uses
a zero height specialization for those targets to preserve fragment Y.
Window shaders still subtract Y from the attachment height. Each constant-index legacy fragment output gets its own
location, so depth-only shaders need no dummy color output.

### Host verification

Run `scripts/test.sh` and `src/vk/scripts/build_host_test.sh`. Set NDK to
the r28c directory for the headless backend and pixel tests. The latter
need a host Vulkan ICD. VK_DRIVER_FILES may point at Mesa's lavapipe JSON.
WYVERN_GLSLANG_DIR can point at a cached glslang 15.1.0 source directory.
The Android executable is a separate target, built with
`cmake --build scripts/.build --target wyvern_vk_selftest` after
`scripts/build.sh`.

### Local shader corpus

Run from the worktree root. Use the Android install asset split from the
same game version as the library. Check the split with
`aapt dump badging "$APK"` first (1.26.70.3 has versionCode 972607003).
The base and ABI splits alone omit the material files.

```sh
mkdir -p build
tools/shaderdump build/game.corpus --materials "$APK" --library "$LIBMINECRAFTPE"
NDK="$NDK" src/vk/scripts/build_host_test.sh -DWYVERN_SHADER_CORPUS="$PWD/build/game.corpus"
```

Either input can also be tested separately. The material input accepts an APK
or an extracted directory. The v26 reader checks pass and variant counts,
the material trailer and an independent count of bgfx markers. For SMPL
materials it uses the host Python cryptography package with the inline
parameters ([format reference](https://github.com/veka0/lazurite/blob/main/src/lazurite/material/material.py)).
Use a fresh output filename. The corpus contains game data and stays under
ignored `build/` outside the mod and tester kit.

Run `src/vk/.build/host_test/wyvern_shader_corpus build/game.corpus` to retest
without rebuilding. Each record has a decimal size, space, shader name,
newline and the original bgfx blob. A zero-size trailer carries the record
count. Every permutation compiles without a disk cache. Fragment stages
pair with the preceding vertex stage, including the shared native clear
vertex shader. The test reads back the remapped locations from SPIR-V and
checks types and names. Setting NDK also exercises descriptor reflection.
Clear the optional CMake setting with `-DWYVERN_SHADER_CORPUS=` to run only
the portable and headless suites.

### Recovery and limits

An initialization failure returns null to the stock GLES factory. Once the
adapter owns live game resources, 0x135add7c–0x135ade10 handles device loss by
destroying the renderer and requesting Noop. A fatal runtime error therefore
requests stock GL at the next GLES factory call. A one-shot
`shader_cache/drawpath-gl-once` marker survives process exit if writable.
The mod leaves the renderer preference intact. A game restart may be needed.

The host tests do not verify Android WSI, shader and texture payloads from
a live game, decoder ABI calls, frame rate, resume or actual GL recovery.
Color readback covers native uncompressed 2D mip data on layer zero. Other
readback and screenshot callbacks remain stubs. Secondary native windows,
external OES images, depth MSAA resolve, descriptor arrays and general
same-image blits are outside this path. The current synchronous staging
uploads and waits before reusing host-visible buffers favor correctness
and need device profiling.

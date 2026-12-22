# Wyvern Boost (`wyvern_boost`) — Design & Clean-Room RE Notes

Works in stock OpenGL ES mode (no Vulkan required). Built specifically for the floor device:
**Infinix X670** (Helio G96 2×A76 + 6×A55 12 nm, ARM Mali-G57 MC2 2-core GPU, 1080×2400 60 Hz, Android 13 / API 33).

## Integration Contract

Root `Wyvern` integration (done by the proxy/integration owner, not touched on branch `boost`):

```cmake
add_subdirectory(src/boost)
target_link_libraries(Wyvern PRIVATE wyvern_boost)
```

```cpp
#include "wyvern_boost.h"
// During mod enable / startup:
wyvern_boost_init(configDir); // e.g. mod data dir or mod root containing data/boost.json
```

## 1. Clean-Room Render Scale Verification (`libminecraftpe.so` 1.26.70.3)

All five targets were independently disassembled with NDK `llvm-objdump` and cross-checked via ELF `.rela.dyn` vtable entries:

| Symbol (internal role) | 1.26.70.3 VA | Role verified from disassembly |
|---|---:|---|
| `ResizeLambdaRun` | `0x907c930` | `operator()` of lambda vtable `0x13a7a1b0` constructed in `MinecraftGame::setRenderingSize` (`0x8fe9380`). Capture layout: `+0x08` = `MinecraftGame*`, `+0x10` = `int32 width`, `+0x14` = `int32 height`. Writes `(float)w/(float)h` to global screen size (`[x23+0x20/+0x24]`), calls `FrameBuilder::setResolution` (`+0xF8`), then calls `FrameBuilder::setRenderResolution` (`+0x100`). |
| `FrameBuilderEndFrame` | `0x1180bafc` | `FrameBuilder` vtable slot `+0x98` (vtable `0x13f7c0b0`, anchored by string `"FrameBuilder - End frame wait for render"`). Processes two `std::vector<ViewDesc>` lists in `x1` (`FrameData`): `+0x38..+0x40` (primary views) and `+0x50..+0x58` (secondary views), both with element stride `0x218` (536 bytes, proved by inverse multiplier `0xf0b7672a07a44c6b` -> `k=67`, `67*8=536`). Each `ViewDesc` has `float viewport[4]` (`x, y, w, h`) at `+0x04..+0x14` and `uint8 isOutputRes` at `+0x210`. |
| `MinecraftGameRefreshSize` | `0x8fe1730` | Reads native width/height from `AppPlatform` (`[self+0x170]` vtable `+0x540/+0x548`) and queues lambda `0x90a1958` onto the game task group (`[self]->vtable[+0xA0]`), which calls `AppPlatform::setScreenSize` (`+0x560`) -> `0x8fe9380` -> `ResizeLambdaRun`. Called safely from the frame-builder thread when the thermal ladder steps scale up or down. |
| `FrameBuilderSetResolution` | `0x11806d8c` | `FrameBuilder` vtable slot `+0xF8`. Stores `uint16` output size at `[self+0x6DA/+0x6DC]`, calls bgfx resize (`0x1352ded0`), and invalidates cached `"Persistent UI Color/Depth"` targets. Used as a runtime vtable anchor. |
| `FrameBuilderSetRenderResolution` | `0x11807208` | `FrameBuilder` vtable slot `+0x100`. Stores clamped `uint16` scene size at `[self+0x6DE/+0x6E0]`. Second runtime vtable anchor. |

Note on `0x90bb734` (`ClientInstance::getMinecraftGame`): verified as two instructions (`ldr x0, [x0, #0x1b0]; ret`). Because `ResizeLambdaRun` already supplies `MinecraftGame*` directly at `[lambda + 0x08]`, we do not need an ambiguous 2-instruction signature for `0x90bb734`.

### Bounds Checks & Auto-Disable

- All 5 byte signatures must resolve uniquely in `libminecraftpe.so` (with `tail16` fallback on the two hooked functions in case another mod hooked them first). Missing any signature disables render scale cleanly.
- All 5 signatures intentionally match `0` times on `1.26.52.3`, `1.26.60.4`, and `1.26.66.1`, preventing blind offset writes on mismatched builds.
- Every hook dereference uses safe `process_vm_readv`/`process_vm_writev` (`readGameMemory`/`writeGameMemory`) and verifies `FrameBuilder`'s live vtable slots `+0xF8` and `+0x100` against `FrameBuilderSetResolution` and `FrameBuilderSetRenderResolution`.
- Dimensions outside `[64, 16384]` pass through untouched; scaled dimensions enforce a 64-pixel short-side floor and even-pixel alignment.
- `FrameData` view lists validate `end >= begin`, `(end - begin) % 0x218 == 0`, and `count <= 64`. Any mismatch disables render scale immediately and forwards cleanly to the original game function.
- `adjustViewportRect` only scales viewports still carrying native coordinates (preventing double-scaling of already-scaled views or corruption of small offscreen targets).

### Stock GLES Bilinear vs. Future SGSR1 Pass

- **Current (`BilinearUpscaler`)**: In stock Simple/Fancy GLES (`upscaleMode == 0`), RenderDragon renders directly to the `[0x6DA, 0x6DC]` backbuffer with zero extra passes, and Android's compositor/HWC performs hardware bilinear upscaling at ~0 ms GPU cost. If a deferred/upscaler mode has distinct `[0x6DA, 0x6DC]` (native output) vs `[0x6DE, 0x6E0]` (scaled scene), views with `ViewDesc[+0x210] != 0` are preserved at native resolution.
- **Future (`IUpscaler` -> `UpscaleMode::Sgsr1`)**: `src/boost/upscaler.hpp` defines a backend-agnostic `IUpscaler` interface (`init`, `shutdown`, `requiresOffscreenTarget`, `dispatch(UpscaleFrameDesc)`). A future BSD-3 Snapdragon GSR 1 pass can plug in here by allocating an offscreen `scaledW x scaledH` 3D color target and dispatching a single-pass `mediump` SGSR1 shader into the native `1080x2400` swapchain before UI views (`ViewDesc[+0x210] != 0`) draw, giving true native-res HUD/UI + sharpened 3D upscaling on Mali-G57 MC2.

## 2. Android Performance & Thermal Management (`android_perf.cpp`)

All Android OS APIs are resolved dynamically via `dlopen`/`dlsym` so `wyvern_boost` compiles cleanly against `android-28` and enables each feature opportunistically at runtime:

- **ADPF `APerformanceHint` (API 31+)**: Scans `/proc/self/task/*/comm` for main/game/render/bgfx threads and adds the observed `eglSwapBuffers` `gettid()`. Reports frame work duration (clamped to `[0.1 ms, 250 ms]`) against target (`1000 / fpsCap` ms, default `16.67 ms`).
- **ADPF `AThermal_getThermalHeadroom` (API 30/31+)**: Polled every 2 seconds on a low-overhead background thread (`forecastSeconds = 10`). Feeds `QualityLadder`:
  - `headroom > 0.85` -> step render scale down `5%` (floor `minScale`, default `55%`).
  - `headroom < 0.60` continuously for `30 s` -> step render scale back up `5%` (ceiling `renderScale`, default `75%`).
  - `[0.60, 0.85]` hysteresis band holds steady and resets the recovery timer.
  - Every step is logged under tag `"Wyvern/boost"` and schedules a game-thread `MinecraftGameRefreshSize` call.
- **`GameManager.setGameState` (API 33+ via JNI)**: Checks `Build.VERSION.SDK_INT >= 33`, resolves `ActivityThread.currentApplication().getSystemService("game")`, sends `loading` at startup and transitions to `gameplay` (`MODE_GAMEPLAY_UNINTERRUPTIBLE`) once frames present. Safely clears JNI exceptions and skips if unavailable.
- **Optional FPS Cap (default `60`)**: Implemented inside the `eglSwapBuffers` hook using `clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME)` to avoid wasting heat above the 60 Hz panel refresh rate without CPU busy-spinning.
- **1 Hz Logcat Status**: Emits one line per second under tag `"Wyvern/boost"`:
  `status: fps=59.9 frame_ms=16.68 scale=75% headroom=0.45 thermal=NONE(0)`

## 3. Configuration (`data/boost.json`)

Default configuration (auto-generated on first run if missing and directory is writable):

```json
{
  "renderScale": 75,
  "adaptive": true,
  "minScale": 55,
  "fpsCap": 60,
  "adpf": true
}
```

| Field | Type | Default | Valid Range / Notes |
|---|---|---:|---|
| `renderScale` | int | `75` | `50..100` (%). Clamped if out of range. |
| `adaptive` | bool | `true` | Enables thermal headroom quality ladder. |
| `minScale` | int | `55` | `50..renderScale` (%). Thermal step-down floor. |
| `fpsCap` | int (or bool) | `60` | `0` = off, else `15..240`. `false` maps to `0`, `true` to `60`. |
| `adpf` | bool | `true` | Enables `APerformanceHint`, `AThermal`, and `GameManager.setGameState`. |

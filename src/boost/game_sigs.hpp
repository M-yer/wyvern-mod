#pragma once

#include <cstddef>
#include <cstdint>

// Shared ARM64 signatures and fields for 1.26.70.3 and 1.26.71.1.
// Reference VAs below are from 70.3. loader/resolve.cpp selects the expected
// RVAs by GNU build ID. scripts/sigscan.sh also checks both hook tails.
namespace wyvern::boost::game {

namespace sig {

// ResizeLambda::operator()(ResizeLambda* self) — ELF VA 0x907c930 in 1.26.70.3.
// Constructed by MinecraftGame::setRenderingSize (0x8fe9380) and executed on the render task queue.
// Capture layout:
//   +0x00: vtable (0x13a7a1b0)
//   +0x08: MinecraftGame* game
//   +0x10: int32_t width  (must be >= 0)
//   +0x14: int32_t height (must be >= 0)
// Writes (float)w/(float)h to global ScreenSize[+0x20/+0x24], calls FrameBuilder::setResolution (+0xF8),
// and calls FrameBuilder::setRenderResolution (+0x100).
constexpr const char *ResizeLambdaRun =
    "FF 83 02 D1 FD 7B 05 A9 F9 33 00 F9 F8 5F 07 A9 F6 57 08 A9 F4 4F 09 A9 FD 43 01 91 58 D0 3B D5 "
    "F6 03 00 AA 08 17 40 F9 A8 83 1F F8 28 00 80 52 13 04 40 F9 68 2E 17 39 ? ? ? ? 60 EA 02 FD "
    "? ? ? ? C9 12 40 B9 ? ? ? ? 20 01 22 1E F5 03 17 AA A0 0E 02 BC C8 16 40 B9 00 01 22 1E";

// FrameBuilder::endFrame(FrameBuilder* self, FrameData* frameData) — ELF VA 0x1180bafc in 1.26.70.3.
// Vtable slot +0x98 on FrameBuilder (vtable 0x13f7c0b0). Consumes two std::vector<ViewDesc> lists
// inside frameData:
//   +0x38..+0x40: views1 (stride 0x218, primary/world views; +0x210 selects scene vs output size)
//   +0x50..+0x58: views2 (stride 0x218, secondary/UI views; uses viewport w/h directly as target)
// Each ViewDesc holds float viewport[4] = {x, y, w, h} at +0x04..+0x14.
constexpr const char *FrameBuilderEndFrame =
    "EC 0F 17 FC EB 2B 01 6D E9 23 02 6D FD 7B 03 A9 FC 6F 04 A9 FA 67 05 A9 F8 5F 06 A9 F6 57 07 A9 "
    "F4 4F 08 A9 FD C3 00 91 FF 07 40 D1 FF 43 27 D1 5A D0 3B D5 F7 03 00 AA FC 03 00 AA 48 17 40 F9 "
    "A8 83 1B F8 E0 8E 42 F8 E1 03 01 F9 60 00 00 B4 ? ? ? ? E0 02 00 36 E0 03 41 F9";

// MinecraftGame::refreshScreenSize(MinecraftGame* self) — ELF VA 0x8fe1730 in 1.26.70.3.
// Reads native screen width/height from AppPlatform ([self+0x170] vtable +0x540/+0x548) and posts
// a task onto the game's task group ([self]->vtable[+0xA0]) that invokes AppPlatform::setScreenSize
// (+0x560) -> MinecraftGame::setRenderingSize (0x8fe9380) -> ResizeLambdaRun (0x907c930).
constexpr const char *MinecraftGameRefreshSize =
    "FF 03 02 D1 FD 7B 05 A9 F6 57 06 A9 F4 4F 07 A9 FD 43 01 91 56 D0 3B D5 D5 1B 98 52 F3 03 00 AA "
    "C8 16 40 F9 B5 D5 BB 72 A8 83 1F F8 08 B0 40 F9 48 02 00 B4 08 01 40 39 A8 02 00 36 60 BA 40 F9 "
    "08 00 40 F9 08 A1 42 F9 00 01 3F D6";

// FrameBuilder::setResolution(FrameBuilder* self, uint32_t w, uint32_t h) — ELF VA 0x11806d8c in 1.26.70.3.
// Vtable slot +0xF8 on FrameBuilder. Used as a runtime vtable identity anchor before modifying any state.
// Stores uint16 outputWidth at [self+0x6DA], outputHeight at [self+0x6DC], and calls bgfx resize (0x1352ded0).
constexpr const char *FrameBuilderSetResolution =
    "FD 7B BD A9 F5 0B 00 F9 F4 4F 02 A9 FD 03 00 91 3F 40 40 71 42 06 00 54 F4 03 01 2A F3 03 00 AA "
    "5F 40 40 71 01 B4 0D 79 A2 05 00 54 68 E6 46 B9 69 02 40 F9 E0 03 13 AA 62 BA 0D 79 F5 03 02 2A";

// FrameBuilder::setRenderResolution(FrameBuilder* self, const float size[2]) — ELF VA 0x11807208 in 1.26.70.3.
// Vtable slot +0x100 on FrameBuilder. Second runtime vtable identity anchor.
// Stores clamped uint16 sceneWidth at [self+0x6DE] and sceneHeight at [self+0x6E0].
constexpr const char *FrameBuilderSetRenderResolution =
    "FD 7B BE A9 F3 0B 00 F9 FD 03 00 91 20 00 40 BD 08 00 38 1E 01 01 23 1E 20 20 20 1E A1 02 00 54 "
    "18 20 20 1E 64 02 00 54 09 B4 4D 79 3F 01 08 6B 28 31 88 1A 08 BC 0D 79 20 04 40 BD";

}  // namespace sig

namespace off {

// ResizeLambda capture layout (verified at 0x8fe93cc..0x8fe93f8 and 0x907c960..0x907c9cc).
constexpr size_t ResizeLambda_game = 0x08;
constexpr size_t ResizeLambda_width = 0x10;
constexpr size_t ResizeLambda_height = 0x14;

// MinecraftGame layout (verified at 0x907c994).
constexpr size_t MinecraftGame_frameBuilder = 0x870;

// FrameBuilder vtable & field offsets (verified at 0x13f7c0b0, 0x11806d8c, 0x11807208, 0x1180bafc).
constexpr size_t FrameBuilder_vtEndFrame = 0x98;
constexpr size_t FrameBuilder_vtSetResolution = 0xF8;
constexpr size_t FrameBuilder_vtSetRenderResolution = 0x100;
constexpr size_t FrameBuilder_outputWidth = 0x6DA;   // uint16_t
constexpr size_t FrameBuilder_outputHeight = 0x6DC;  // uint16_t
constexpr size_t FrameBuilder_sceneWidth = 0x6DE;    // uint16_t
constexpr size_t FrameBuilder_sceneHeight = 0x6E0;   // uint16_t

// FrameData layout passed in x1 to FrameBuilder::endFrame (verified at 0x1180cf68, 0x1180d5a0).
constexpr size_t FrameData_views1Begin = 0x38;
constexpr size_t FrameData_views1End = 0x40;
constexpr size_t FrameData_views2Begin = 0x50;
constexpr size_t FrameData_views2End = 0x58;

// ViewDesc element layout in both views1 and views2 (verified at 0x1180c44c, 0x1180d038, 0x1180d610).
constexpr size_t ViewDesc_stride = 0x218;
constexpr size_t ViewDesc_viewport = 0x04;     // float[4]: x, y, width, height
constexpr size_t ViewDesc_isOutputRes = 0x210; // uint8_t (0 = scene res, non-zero = output/UI res)

// Maximum views sanity cap per list in a single frame.
constexpr size_t kMaxViewsPerList = 64;

}  // namespace off

using ResizeLambdaRunFn = void (*)(void *lambda);
using FrameBuilderEndFrameFn = void (*)(void *frameBuilder, void *frameData);
using MinecraftGameRefreshSizeFn = void (*)(void *minecraftGame);

}  // namespace wyvern::boost::game

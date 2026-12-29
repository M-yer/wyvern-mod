#pragma once

#include "upscaler.hpp"  // sharpening range

namespace wyvern::boost {

// Installs the frame producer clock. Zero leaves scaling disabled. The game is never resized;
// the Vulkan adapter reads renderScaleActivePercent() and scales only its world target.
bool renderScaleInstall(int initialScalePercent);

// Unhooks render-scale detours and resets state.
void renderScaleShutdown();

// Updates target render scale (50..100%), applied on the next submitted frame.
void renderScaleSetTarget(int scalePercent);

// Currently requested live target render scale percent (starts at 100 until moved live).
int renderScaleTarget();

// Updates live sharpening strength (0..100%; 0 = off, no extra pass).
void renderScaleSetSharpening(int sharpeningPercent);

// Currently active live sharpening strength (0..100%).
int renderScaleSharpening();

// Currently effective render scale percent (returns 100 when disabled).
int renderScaleActivePercent();

// True if render-scale hooks are installed and installed.
bool renderScaleEnabled();

}  // namespace wyvern::boost

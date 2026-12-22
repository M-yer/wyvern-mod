#pragma once

#include "upscaler.hpp"

namespace wyvern::boost {

// Zero installs only the frame producer clock, without touching dimensions.
// Resolves 1.26.70.3 render-scale signatures, validates anchors, and installs hooks.
// On any signature miss or runtime ABI mismatch, logs an error and disables render scale cleanly.
bool renderScaleInstall(int initialScalePercent);

// Unhooks render-scale detours and resets state.
void renderScaleShutdown();

// Updates target render scale (50..100%) and schedules a game-thread screen size refresh.
void renderScaleSetTarget(int scalePercent);

// Currently requested live target render scale percent (starts at 100 until moved live).
int renderScaleTarget();

// Updates live sharpening strength (0..100%; 0 = off, no extra pass).
void renderScaleSetSharpening(int sharpeningPercent);

// Currently active live sharpening strength (0..100%).
int renderScaleSharpening();

// Currently effective render scale percent (returns 100 when disabled).
int renderScaleActivePercent();

// True if render-scale hooks are installed and healthy (no runtime mismatch).
bool renderScaleEnabled();

// Returns the active spatial upscaler (BilinearUpscaler by default; SGSR1 extension point).
IUpscaler &renderScaleUpscaler();

}  // namespace wyvern::boost

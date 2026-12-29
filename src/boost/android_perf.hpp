#pragma once

#include "boost_config.hpp"

namespace wyvern::boost {

// Scale and sharpening for private GL Turbo world targets. Never changes the game's output resolution.
int turboScale();
int turboSharpening();
void paceTurbo();
int thermalStatus();  // AThermalStatus, or -1 when unknown

// Starts Android performance & thermal management:
//   - APerformanceHint session for main + render threads (optional, API 31+)
//   - AThermal_getThermalHeadroom 2 s polling + adaptive quality ladder (optional, API 30/31+)
//   - GameManager.setGameState(loading/gameplay) via JNI (optional, API 33+)
//   - eglSwapBuffers hook for frame timing, optional FPS cap (default 60), and 1 Hz status line
void androidPerfStart(const BoostConfig &cfg);

// Stops background threads, releases ADPF/Thermal sessions, and unhooks eglSwapBuffers.
void androidPerfShutdown();

}  // namespace wyvern::boost

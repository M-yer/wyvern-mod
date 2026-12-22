#pragma once

#ifdef __cplusplus
#include "../loader/config.hpp"
void startPerformance(const char *dir, const wyvern::Config &settings, void *vm = nullptr);
extern "C" {
#endif

// Initializes Wyvern Boost (render scale, ADPF performance hints, thermal adaptive ladder,
// GameManager state hints, optional FPS cap, and 1 Hz logcat telemetry under tag "Wyvern/boost").
// Safe to call once from Wyvern's main.cpp; subsequent calls are no-ops.
// configDir: mod directory containing data/boost.json (or the data/ directory itself); may be NULL.
// renderScale: saved slider value (50..100); launch always starts at native 100% until changed live.
void wyvern_boost_init(const char *configDir, int renderScale);

// Optional clean teardown for tests or mod unload.
void wyvern_boost_shutdown(void);

#ifdef __cplusplus
}
#endif

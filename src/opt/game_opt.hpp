#pragma once

#include "loader/config.hpp"
#include "loader/resolve.hpp"

namespace wyvern::opt {

// Updates live optimization toggles (safe to call from Mod Menu / UI thread).
void applyConfig(const Config &cfg);

// Installs game-side CPU optimization hooks on supported builds.
// Each signature is verified unique before hooking; any missing target leaves only
// that optimization inactive and never crashes.
void installHooks(const Targets &targets, const Config &cfg);

// Removes all installed game-side optimization hooks.
void uninstallHooks();

}  // namespace wyvern::opt

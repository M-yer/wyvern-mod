#pragma once

#include "loader/config.hpp"
#include "loader/resolve.hpp"

#include <filesystem>

namespace wyvern::adapter {

// Called once before installing hooks, outside the render thread.
void probeDisplayRate(void *javaVm);

// Creates a 59-slot RenderDragon 1.26.70.3 RendererContextI-compatible Vulkan adapter.
// On failure the caller handles the configured recovery policy.
void *createVulkanAdapter(const Targets &targets,
                          const Config &config,
                          const std::filesystem::path &dataDir,
                          const void *initArg);

// Destroys a renderer previously returned by createVulkanAdapter (idempotent / null-safe).
void destroyVulkanAdapter(void *renderer);

}  // namespace wyvern::adapter

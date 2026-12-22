#pragma once

#include <cstdint>

namespace wyvern::boost {

// Upscaler backend selector.
// Bilinear: zero-extra-pass hardware/compositor bilinear upscale (default).
// Sgsr1: reserved extension point for Snapdragon Game Super Resolution 1 (BSD-3, single-pass spatial).
//        Not implemented yet per BRIEF.md; interface kept backend-agnostic (GLES / Vulkan 1.1).
enum class UpscaleMode {
  Bilinear = 0,
  Sgsr1 = 1,
};

inline constexpr int kMinSharpening = 0;
inline constexpr int kMaxSharpening = 100;
inline constexpr int kDefaultSharpening = 0;

// Maps menu sharpening [0..100] to SGSR1 edgeSharpness (1.0 = neutral, 2.0 = standard, 3.0 = strong).
inline float sharpeningToEdgeSharpness(int sharpening) noexcept {
  const int clamped = sharpening < kMinSharpening ? kMinSharpening
                    : (sharpening > kMaxSharpening ? kMaxSharpening : sharpening);
  return 1.0f + 2.0f * (static_cast<float>(clamped) / 100.0f);
}

// Maps menu sharpening [0..100] to normalized RCAS strength [0.0..1.0]. 0 = disabled.
inline float sharpeningToStrength(int sharpening) noexcept {
  const int clamped = sharpening < kMinSharpening ? kMinSharpening
                    : (sharpening > kMaxSharpening ? kMaxSharpening : sharpening);
  return static_cast<float>(clamped) / 100.0f;
}

// True only when sharpening > 0; 0 adds no extra sharpening pass or cost.
inline bool sharpeningRequiresPass(int sharpening) noexcept {
  return sharpening > kMinSharpening;
}

struct UpscaleFrameDesc {
  int32_t inputWidth = 0;    // Scaled 3D render target width
  int32_t inputHeight = 0;   // Scaled 3D render target height
  int32_t outputWidth = 0;   // Native display/UI width
  int32_t outputHeight = 0;  // Native display/UI height
  uint64_t inputColorHandle = 0;   // Backend texture/image handle (GLuint or VkImageView)
  uint64_t outputTargetHandle = 0; // Backend FBO/render target handle (0 = default framebuffer)
  float edgeSharpness = 1.0f;      // SGSR1 edge-adaptive sharpening parameter (1.0 = neutral)
  float sharpness = 0.0f;          // Normalized sharpening strength [0..1] (0 = off, no extra pass)
};

// Abstract interface for spatial upscaling passes between the scaled 3D pass and native-res HUD/UI.
class IUpscaler {
public:
  virtual ~IUpscaler() = default;

  virtual UpscaleMode mode() const noexcept = 0;
  virtual const char *name() const noexcept = 0;

  // Initializes GPU resources for the active graphics context. Returns false on failure.
  virtual bool init() = 0;

  // Releases GPU resources on context loss or shutdown.
  virtual void shutdown() = 0;

  // True if the upscaler inserts an explicit shader pass (false for built-in bilinear blit).
  virtual bool requiresOffscreenTarget() const noexcept = 0;

  // Executes the upscaling pass for the current frame. Returns true if handled.
  virtual bool dispatch(const UpscaleFrameDesc &desc) = 0;
};

// Default pass-through upscaler relying on the game/compositor's hardware bilinear filter.
class BilinearUpscaler final : public IUpscaler {
public:
  UpscaleMode mode() const noexcept override { return UpscaleMode::Bilinear; }
  const char *name() const noexcept override { return "bilinear"; }
  bool init() override { return true; }
  void shutdown() override {}
  bool requiresOffscreenTarget() const noexcept override { return false; }
  bool dispatch(const UpscaleFrameDesc &desc) override {
    return desc.inputWidth > 0 && desc.inputHeight > 0 && desc.outputWidth > 0 && desc.outputHeight > 0;
  }
};

}  // namespace wyvern::boost

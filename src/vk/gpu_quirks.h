#pragma once

#include "vk/device_policy.h"

#include <string>

namespace wyvern::vk {

constexpr uint32_t kVendorArm = 0x13B5;
constexpr uint32_t kVendorImagination = 0x1010;

// Known driver bugs, keyed on vendorId and the driver's major version (Arm: rNN of rNNpM).
// Source: Wyvern-opt/research/helper-vendor-quirks.md. Flags the backend must apply are
// listed there too; policy-level ones are applied in resolveCapabilityTier.
struct GpuQuirks {
  bool disableMsaa = false;               // Mali: MSAA resolve crashes on G52/G72 drivers
  bool avoidClearOnlyPass = false;        // Mali Bifrost: empty/clear-only render passes corrupt output
  bool sameDepthStencilLoadOp = false;    // Mali: mixed LOAD/CLEAR on depth vs stencil breaks
  bool stencilDiscardBug = false;         // Mali driver < r40: discard + stencil
  bool swapchainWidthAlign32 = false;     // PowerVR: swapchain width must be a multiple of 32
};

inline GpuQuirks gpuQuirksFor(uint32_t vendorId, uint32_t driverVersion) {
  GpuQuirks q;
  if (vendorId == kVendorArm) {
    q.disableMsaa = q.avoidClearOnlyPass = q.sameDepthStencilLoadOp = true;
    q.stencilDiscardBug = vkVersionMajor(driverVersion) < 40;
  } else if (vendorId == kVendorImagination) {
    q.swapchainWidthAlign32 = true;
  }
  return q;
}

inline std::string formatGpuQuirks(const GpuQuirks &q) {
  std::string s;
  auto add = [&](bool on, const char *name) {
    if (on) s += (s.empty() ? "" : ",") + std::string(name);
  };
  add(q.disableMsaa, "noMsaa");
  add(q.avoidClearOnlyPass, "avoidClearOnlyPass");
  add(q.sameDepthStencilLoadOp, "sameDepthStencilLoadOp");
  add(q.stencilDiscardBug, "stencilDiscardBug");
  add(q.swapchainWidthAlign32, "swapchainWidthAlign32");
  return s.empty() ? "none" : s;
}

}  // namespace wyvern::vk

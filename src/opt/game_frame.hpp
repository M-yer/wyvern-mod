#pragma once

#include <atomic>
#include <cstdint>

namespace wyvern::opt {

// Counts game frames (FrameBuilder::endFrame, producer thread). 0 = that hook is not installed.
inline std::atomic<uint32_t> gameFrame{0};

}  // namespace wyvern::opt

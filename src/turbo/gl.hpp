#pragma once

#include "abi/rd_1_26_70.h"
#include "loader/config.hpp"
#include "loader/resolve.hpp"

namespace wyvern::turbo {
namespace rd = abi::rd_1_26_70;
void install(const Targets &targets, const Config &config);
void uninstall();
void begin(const Config &config, const rd::Frame *frame);
void end();
void pollFence();
void release();
}  // namespace wyvern::turbo

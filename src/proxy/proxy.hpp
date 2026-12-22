#pragma once

#include "loader/config.hpp"
#include "loader/resolve.hpp"

#include <filesystem>

namespace wyvern {

bool installProxyHooks(const Targets &targets,
                       const Config &config,
                       const std::filesystem::path &dataDir = {});
void uninstallProxyHooks();

}  // namespace wyvern

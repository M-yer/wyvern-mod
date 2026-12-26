#pragma once

#include <atomic>
#include <cstdint>
#include <string>

namespace wyvern::metrics {

enum class Source { None, Timer, Timestamp, Fence };
inline std::atomic_bool enabled{false};
int64_t now();
void reset(bool measure);
void mainFrame();
void present(int64_t at = now());
void gpu(int64_t elapsed, Source source);
void thermal(int status, float headroom, int batteryTenths);
void chunks(int distance);
std::string summary(bool compact = false, bool chinese = false);

struct Submit {
  int64_t start;
  Submit();
  ~Submit();
};

}  // namespace wyvern::metrics

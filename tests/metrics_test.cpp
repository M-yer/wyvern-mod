#include "loader/metrics.hpp"
#include "boost/quality_ladder.hpp"
#include <cassert>
#include <cstdio>
#include <ctime>

using namespace wyvern;
using namespace metrics;
int main() {
  assert(boost::heatCap(120, 1) == 60 && boost::heatCap(60, 1) == 45);
  assert(boost::heatCap(45, 1) == 30 && boost::heatCap(30, 2) == 30 && !boost::heatCap(0, 2));
  reset(false);
  assert(summary() == "Measurement off");
  reset(true);
  thermal(2, .78f, 348);
  chunks(12);
  int64_t t = 1;
  present(t);
  for (int i = 0; i < 6100; ++i) {
    mainFrame();
    { Submit timing; }
    gpu(9000000, Source::Timer);
    present(t += 10000000);
  }
  const auto report = summary();
  for (auto s : {"GPU-bound", "100.00 FPS", "low 100.00", "6000 frames", "thermal moderate",
                 "34.80 C", "chunks 12", "0.78", "GL timer"}) assert(report.find(s) != report.npos);
  present(t += 3000000000);
  assert(summary().find("waiting") != std::string::npos);
  for (int i = 0; i < 100; ++i) {
    gpu(2000000, Source::Fence);
    present(t += i ? 10000000 : 50000000);
  }
  assert(summary().find("1% low 20.00") != std::string::npos);
  assert(summary().find("fence estimate") != std::string::npos);
  assert(summary().find("insufficient") != std::string::npos);
  // Make CPU work deterministic without relying on scheduling or sleeping.
  for (const auto *label : {"CPU-bound", "balanced"}) {
    reset(true);
    present(t);
    for (int i = 0; i < 100; ++i) {
      mainFrame();
      {
        Submit timing;
        timing.start -= 8000000;
      }
      gpu(label[0] == 'C' ? 1000000 : 8000000, Source::Timestamp);
      present(t += 10000000);
    }
    assert(summary().find(label) != std::string::npos);
  }
  std::puts("[PASS] thermal cap, 60-second eviction, 1% lows, pause, GPU timing and missing clocks");
}

#include "metrics.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <mutex>
#include <numeric>
#include <vector>

namespace wyvern::metrics {
namespace {
constexpr int64_t second = 1000000000;
constexpr size_t capacity = 60 * 256;
struct Average {
  int64_t sum = 0;
  unsigned count = 0;
  void add(int64_t n) {
    if (n > 0 && n <= 2 * second) { sum += n; ++count; }
  }
  double ms() const { return count ? sum * 1e-6 / count : -1; }
};
struct Sample {
  int64_t at, duration;
  Average main, submit, gpu;
  Source source;
};
std::mutex mutex;
std::array<Sample, capacity> samples;
size_t cursor, used;
Sample pending{};
int64_t last;
int heat, battery, distance;
float pressure;
std::atomic<unsigned> generation{};

int64_t threadTime() {
  timespec ts{};
  return clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0 ? ts.tv_sec * second + ts.tv_nsec : 0;
}
std::string number(double value) {
  if (value < 0 || !std::isfinite(value)) return "n/a";
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%.2f", value);
  return buf;
}
}  // namespace

int64_t now() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * second + ts.tv_nsec;
}

void reset(bool measure) {
  std::lock_guard lock(mutex);
  last = used = cursor = 0;
  pending = {};
  heat = battery = distance = -1;
  pressure = -1;
  ++generation;
  enabled = measure;
}

// Sample the producer thread itself at FrameBuilder::endFrame. The Android
// activity thread often spends the entire frame asleep.
void mainFrame() {
  if (!enabled) return;
  thread_local int64_t prev = 0;
  thread_local unsigned epoch = 0;
  const auto current = threadTime();
  std::lock_guard lock(mutex);
  if (epoch == generation && prev) pending.main.add(current - prev);
  epoch = generation;
  prev = current;
}

Submit::Submit() : start(enabled ? threadTime() : 0) {}
Submit::~Submit() {
  if (!start) return;
  const auto elapsed = threadTime() - start;
  std::lock_guard lock(mutex);
  pending.submit.add(elapsed);
}

void gpu(int64_t elapsed, Source source) {
  std::lock_guard lock(mutex);
  pending.gpu.add(elapsed);
  pending.source = source;
}

void present(int64_t at) {
  if (!enabled) return;
  std::lock_guard lock(mutex);
  if (last && at > last && at - last <= 2 * second) {
    pending.at = at;
    pending.duration = at - last;
    samples[cursor] = pending;
    cursor = (cursor + 1) % capacity;
    used = std::min(used + 1, capacity);
  } else {
    used = 0;
  }
  last = at;
  pending = {};
}

void thermal(int status, float headroom, int batteryTenths) {
  std::lock_guard lock(mutex);
  heat = status;
  pressure = headroom;
  battery = batteryTenths;
}
void chunks(int value) {
  std::lock_guard lock(mutex);
  distance = value;
}

std::string summary(bool compact, bool chinese) {
  if (!enabled) return chinese ? "测量已关闭" : "Measurement off";
  Average main, submit, gpuTime;
  Source source = Source::None;
  std::vector<int64_t> frames;
  frames.reserve(capacity);
  int status, temp, chunks;
  float headroom;
  {
    std::lock_guard lock(mutex);
    status = heat;
    temp = battery;
    chunks = distance;
    headroom = pressure;
    for (size_t i = 0; i < used; ++i) {
      const auto &s = samples[(cursor + capacity - i - 1) % capacity];
      if (last - s.at >= 60 * second) break;
      frames.push_back(s.duration);
      auto merge = [](Average &a, Average b) { a.sum += b.sum; a.count += b.count; };
      merge(main, s.main);
      merge(submit, s.submit);
      if (source == Source::None) source = s.source;
      if (source == s.source) merge(gpuTime, s.gpu);
    }
  }
  if (frames.empty()) return chinese ? "60 秒测量等待帧" : "60s measurement waiting for frames";
  const auto total = std::accumulate(frames.begin(), frames.end(), int64_t{});
  const double frame = total * 1e-6 / frames.size();
  const auto worst = (frames.size() + 99) / 100;
  std::partial_sort(frames.begin(), frames.begin() + worst, frames.end(), std::greater<>());
  const double low = worst * 1e9 / std::accumulate(frames.begin(), frames.begin() + worst, int64_t{});
  const auto cpu = std::max(main.ms(), submit.ms());
  const auto device = gpuTime.ms();
  const char *bound = "insufficient samples";
  if (frames.size() >= 30 && std::min({main.count, submit.count, gpuTime.count}) >= frames.size() / 2) {
    bound = cpu > 1.2 * device && cpu >= .65 * frame ? "CPU-bound" :
            device > 1.2 * cpu && device >= .65 * frame ? "GPU-bound" : "balanced";
  }
  const char *method = source == Source::Timer ? "GL timer" : source == Source::Timestamp ? "VK timestamps" :
                       source == Source::Fence ? "fence estimate, includes queue and polling delay" : "unavailable";
  constexpr const char *levels[] = {"none","light","moderate","severe","critical","emergency","shutdown"};
  if (chinese) {
    const bool sufficient =
        frames.size() >= 30 && std::min({main.count, submit.count, gpuTime.count}) >= frames.size() / 2;
    const char *boundZh = "样本不足";
    if (sufficient) {
      boundZh = cpu > 1.2 * device && cpu >= .65 * frame ? "CPU 受限" :
                device > 1.2 * cpu && device >= .65 * frame ? "GPU 受限" : "均衡";
    }
    const char *methodZh = source == Source::Timer ? "GL 计时器" :
                           source == Source::Timestamp ? "VK 时间戳" :
                           source == Source::Fence ? "围栏估算，含队列与轮询延迟" : "不可用";
    constexpr const char *levelsZh[] = {"无", "轻度", "中度", "严重", "危急", "紧急", "关机"};
    std::string line = "60 秒 " + number(1000/frame) + " FPS / 1% 低帧 " + number(low) +
      " | 主线程 " + number(main.ms()) + " 提交 " + number(submit.ms()) +
      " GPU " + (source == Source::Fence ? "~" : "") + number(device) + " ms | 温控 " +
      (status >= 0 && status <= 6 ? levelsZh[status] : "无数据") +
      " | 电池 " + number(temp * .1) + " °C | 区块 " + (chunks > 0 ? std::to_string(chunks) : "无数据");
    if (compact) return line;
    return line + "\n最近 " + number(total * 1e-9) + " 秒（" + std::to_string(frames.size()) +
      " 帧）" + boundZh + (source == Source::Fence ? "（暂定）" : "") +
      "\n每帧 " + number(frame) + " ms，CPU 线程时钟（main = FrameBuilder），GPU " + methodZh +
      "，样本 main/submit/GPU " + std::to_string(main.count) + "/" + std::to_string(submit.count) +
      "/" + std::to_string(gpuTime.count) + "，AThermal 余量 " + number(headroom);
  }
  std::string line = "60s " + number(1000/frame) + " FPS / 1% low " + number(low) +
    " | main " + number(main.ms()) + " submit " + number(submit.ms()) +
    " GPU " + (source == Source::Fence ? "~" : "") + number(device) + " ms | thermal " +
    (status >= 0 && status <= 6 ? levels[status] : "n/a") +
    " | battery " + number(temp * .1) + " C | chunks " + (chunks > 0 ? std::to_string(chunks) : "n/a");
  if (compact) return line;
  return line + "\nLast " + number(total * 1e-9) + " s (" + std::to_string(frames.size()) +
    " frames) " + bound + (source == Source::Fence ? " (tentative)" : "") +
    "\nFrame " + number(frame) + " ms, CPU thread clocks (main = FrameBuilder), GPU " + method +
    ", samples main/submit/GPU " + std::to_string(main.count) + "/" + std::to_string(submit.count) +
    "/" + std::to_string(gpuTime.count) + ", AThermal headroom " + number(headroom);
}
}  // namespace wyvern::metrics

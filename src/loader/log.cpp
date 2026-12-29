#include "loader/log.hpp"
#include "loader/status.hpp"

#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <ctime>
#include <mutex>
#include <string>
#include <system_error>

#ifdef __ANDROID__
#include <android/log.h>
#endif

namespace wyvern {
namespace {

constexpr const char *kLogTag = "Wyvern";
constexpr uintmax_t kMaxLogBytes = 2u * 1024u * 1024u;

std::mutex gLogMutex;
FILE *gLogFile = nullptr;

enum class Level { Info, Warn, Error };

const char *levelTag(Level level) {
  switch (level) {
    case Level::Info:  return "I";
    case Level::Warn:  return "W";
    case Level::Error: return "E";
  }
  return "I";
}

#ifdef __ANDROID__
int androidPriority(Level level) {
  switch (level) {
    case Level::Info:  return ANDROID_LOG_INFO;
    case Level::Warn:  return ANDROID_LOG_WARN;
    case Level::Error: return ANDROID_LOG_ERROR;
  }
  return ANDROID_LOG_INFO;
}
#endif

void writeFormatted(Level level, const char *fmt, va_list args) {
  char stackBuf[1024];
  va_list copy;
  va_copy(copy, args);
  int needed = std::vsnprintf(stackBuf, sizeof(stackBuf), fmt, args);
  std::string heapBuf;
  const char *msg = stackBuf;
  if (needed < 0) {
    msg = "<log format error>";
  } else if (static_cast<size_t>(needed) >= sizeof(stackBuf)) {
    heapBuf.resize(static_cast<size_t>(needed) + 1);
    std::vsnprintf(heapBuf.data(), heapBuf.size(), fmt, copy);
    msg = heapBuf.c_str();
  }
  va_end(copy);
  if (level == Level::Error) status::setError(msg);

#ifdef __ANDROID__
  __android_log_print(androidPriority(level), kLogTag, "%s", msg);
#else
  std::fprintf(stderr, "[%s/%s] %s\n", kLogTag, levelTag(level), msg);
#endif

  std::lock_guard lock(gLogMutex);
  if (!gLogFile) return;

  const auto now = std::chrono::system_clock::now();
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                      now.time_since_epoch()) %
                  1000;
  const std::time_t tt = std::chrono::system_clock::to_time_t(now);
  std::tm localTm{};
  localtime_r(&tt, &localTm);

  std::fprintf(gLogFile, "%02d:%02d:%02d.%03d [%s] %s\n",
               localTm.tm_hour, localTm.tm_min, localTm.tm_sec,
               static_cast<int>(ms.count()), levelTag(level), msg);
  // Every line: a native crash or forced restart must not take the log with it.
  std::fflush(gLogFile);
}

}  // namespace

void logInit(const std::filesystem::path &filePath) {
  std::lock_guard lock(gLogMutex);
  if (gLogFile) {
    std::fclose(gLogFile);
    gLogFile = nullptr;
  }
  if (filePath.empty()) return;

  std::error_code ec;
  if (filePath.has_parent_path()) {
    std::filesystem::create_directories(filePath.parent_path(), ec);
  }
  if (std::filesystem::exists(filePath, ec)) {
    const auto sz = std::filesystem::file_size(filePath, ec);
    if (!ec && sz > kMaxLogBytes) {
      auto rotated = filePath;
      rotated += ".1";
      std::filesystem::rename(filePath, rotated, ec);
    }
  }
  gLogFile = std::fopen(filePath.c_str(), "a");
  if (gLogFile) {
    std::fprintf(gLogFile, "=== Wyvern session start ===\n");
    std::fflush(gLogFile);
  }
}

void logShutdown() {
  std::lock_guard lock(gLogMutex);
  if (gLogFile) {
    std::fflush(gLogFile);
    std::fclose(gLogFile);
    gLogFile = nullptr;
  }
}

void logFlush() {
  std::lock_guard lock(gLogMutex);
  if (gLogFile) {
    std::fflush(gLogFile);
  }
}

void logInfo(const char *fmt, ...) {
  va_list args;
  va_start(args, fmt);
  writeFormatted(Level::Info, fmt, args);
  va_end(args);
}

void logWarn(const char *fmt, ...) {
  va_list args;
  va_start(args, fmt);
  writeFormatted(Level::Warn, fmt, args);
  va_end(args);
}

void logError(const char *fmt, ...) {
  va_list args;
  va_start(args, fmt);
  writeFormatted(Level::Error, fmt, args);
  va_end(args);
}

}  // namespace wyvern

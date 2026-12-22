#include "boost_log.hpp"
#include "../loader/status.hpp"

#include <cstdarg>
#include <cstdio>
#include <string>

#ifdef __ANDROID__
#include <android/log.h>
#endif

namespace wyvern::boost {
namespace {

enum class LogLevel { Info, Warn, Error };

void emitLog(LogLevel level, const char *fmt, va_list args) {
  char stackBuf[1024];
  va_list copy;
  va_copy(copy, args);
  const int needed = std::vsnprintf(stackBuf, sizeof(stackBuf), fmt, args);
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
  if (level == LogLevel::Error) status::setError(msg);

#ifdef __ANDROID__
  int prio = ANDROID_LOG_INFO;
  if (level == LogLevel::Warn) prio = ANDROID_LOG_WARN;
  else if (level == LogLevel::Error) prio = ANDROID_LOG_ERROR;
  __android_log_print(prio, kLogTag, "%s", msg);
#else
  const char *tag = "I";
  if (level == LogLevel::Warn) tag = "W";
  else if (level == LogLevel::Error) tag = "E";
  std::fprintf(stderr, "[%s/%s] %s\n", kLogTag, tag, msg);
#endif
}

}  // namespace

void logInfo(const char *fmt, ...) {
  va_list args;
  va_start(args, fmt);
  emitLog(LogLevel::Info, fmt, args);
  va_end(args);
}

void logWarn(const char *fmt, ...) {
  va_list args;
  va_start(args, fmt);
  emitLog(LogLevel::Warn, fmt, args);
  va_end(args);
}

void logError(const char *fmt, ...) {
  va_list args;
  va_start(args, fmt);
  emitLog(LogLevel::Error, fmt, args);
  va_end(args);
}

}  // namespace wyvern::boost

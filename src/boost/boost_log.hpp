#pragma once

namespace wyvern::boost {

// Logcat tag required by BRIEF.md: "Wyvern/boost".
inline constexpr const char *kLogTag = "Wyvern/boost";

void logInfo(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void logWarn(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void logError(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

}  // namespace wyvern::boost

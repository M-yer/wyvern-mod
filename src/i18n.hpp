#pragma once

#include <string>
#include <string_view>

namespace wyvern::i18n {

// True when the Mod Menu should use Simplified Chinese. On Android this follows
// the system language (Locale.getDefault().getLanguage() starting with "zh").
// The WYVERN_UI_LANG environment variable (zh / en) overrides detection; the
// host tests use it to exercise the Chinese strings. The answer is cached.
bool chinese();

// Returns the Simplified Chinese text for an English UI string. Unknown strings
// and English systems return `english` unchanged.
std::string tr(std::string_view english);

}  // namespace wyvern::i18n

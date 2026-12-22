#include "loader/config.hpp"

#include "boost/boost_config.hpp"
#include "boost/upscaler.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>

namespace wyvern {
namespace {

constexpr uint32_t kMaxFirstCallsPerSlot = 64;

struct JsonCursor {
  std::string_view src;
  size_t pos = 0;

  void skipWs() {
    while (pos < src.size() &&
           (src[pos] == ' ' || src[pos] == '\t' || src[pos] == '\r' || src[pos] == '\n')) {
      ++pos;
    }
  }

  bool eof() const { return pos >= src.size(); }
  char peek() const { return pos < src.size() ? src[pos] : '\0'; }

  bool consume(char c) {
    skipWs();
    if (pos < src.size() && src[pos] == c) {
      ++pos;
      return true;
    }
    return false;
  }

  bool parseString(std::string &out) {
    skipWs();
    if (eof() || src[pos] != '"') return false;
    ++pos;
    out.clear();
    while (pos < src.size()) {
      char c = src[pos++];
      if (c == '"') return true;
      if (static_cast<unsigned char>(c) < 0x20) return false;
      if (c == '\\') {
        if (pos >= src.size()) return false;
        char esc = src[pos++];
        switch (esc) {
          case '"':  out.push_back('"'); break;
          case '\\': out.push_back('\\'); break;
          case '/':  out.push_back('/'); break;
          case 'b':  out.push_back('\b'); break;
          case 'f':  out.push_back('\f'); break;
          case 'n':  out.push_back('\n'); break;
          case 'r':  out.push_back('\r'); break;
          case 't':  out.push_back('\t'); break;
          case 'u': {
            if (pos + 4 > src.size()) return false;
            unsigned code = 0;
            for (int i = 0; i < 4; ++i) {
              char h = src[pos++];
              unsigned v = 0;
              if (h >= '0' && h <= '9') v = static_cast<unsigned>(h - '0');
              else if (h >= 'a' && h <= 'f') v = static_cast<unsigned>(h - 'a' + 10);
              else if (h >= 'A' && h <= 'F') v = static_cast<unsigned>(h - 'A' + 10);
              else return false;
              code = (code << 4) | v;
            }
            if (code < 0x80) out.push_back(static_cast<char>(code));
            else out.push_back('?');
            break;
          }
          default:
            return false;
        }
      } else {
        out.push_back(c);
      }
    }
    return false;
  }

  bool parseBool(bool &out) {
    skipWs();
    if (src.substr(pos).starts_with("true")) {
      pos += 4;
      out = true;
      return true;
    }
    if (src.substr(pos).starts_with("false")) {
      pos += 5;
      out = false;
      return true;
    }
    return false;
  }

  bool parseUint(uint64_t &out) {
    skipWs();
    if (eof() || !std::isdigit(static_cast<unsigned char>(src[pos]))) return false;
    uint64_t val = 0;
    if (src[pos] == '0') {
      ++pos;
      if (!eof() && std::isdigit(static_cast<unsigned char>(src[pos]))) return false;
      out = 0;
      return true;
    }
    while (pos < src.size() && std::isdigit(static_cast<unsigned char>(src[pos]))) {
      const uint64_t digit = static_cast<uint64_t>(src[pos] - '0');
      if (val > (UINT64_MAX - digit) / 10) val = UINT64_MAX;
      else val = val * 10 + digit;
      ++pos;
    }
    out = val;
    return true;
  }

  bool skipNumber() {
    skipWs();
    size_t start = pos;
    if (!eof() && src[pos] == '-') ++pos;
    if (eof()) return false;
    if (src[pos] == '0') {
      ++pos;
    } else if (std::isdigit(static_cast<unsigned char>(src[pos]))) {
      while (!eof() && std::isdigit(static_cast<unsigned char>(src[pos]))) ++pos;
    } else {
      return false;
    }
    if (!eof() && src[pos] == '.') {
      ++pos;
      if (eof() || !std::isdigit(static_cast<unsigned char>(src[pos]))) return false;
      while (!eof() && std::isdigit(static_cast<unsigned char>(src[pos]))) ++pos;
    }
    if (!eof() && (src[pos] == 'e' || src[pos] == 'E')) {
      ++pos;
      if (!eof() && (src[pos] == '+' || src[pos] == '-')) ++pos;
      if (eof() || !std::isdigit(static_cast<unsigned char>(src[pos]))) return false;
      while (!eof() && std::isdigit(static_cast<unsigned char>(src[pos]))) ++pos;
    }
    return pos > start;
  }

  bool skipValue(int depth = 0) {
    if (depth > 32) return false;
    skipWs();
    if (eof()) return false;
    const char c = peek();
    if (c == '"') {
      std::string dummy;
      return parseString(dummy);
    }
    if (c == '{') {
      ++pos;
      if (consume('}')) return true;
      for (;;) {
        std::string key;
        if (!parseString(key) || !consume(':') || !skipValue(depth + 1)) return false;
        if (consume('}')) return true;
        if (!consume(',')) return false;
      }
    }
    if (c == '[') {
      ++pos;
      if (consume(']')) return true;
      for (;;) {
        if (!skipValue(depth + 1)) return false;
        if (consume(']')) return true;
        if (!consume(',')) return false;
      }
    }
    if (src.substr(pos).starts_with("true"))  { pos += 4; return true; }
    if (src.substr(pos).starts_with("false")) { pos += 5; return true; }
    if (src.substr(pos).starts_with("null"))  { pos += 4; return true; }
    return skipNumber();
  }
};

std::string toLowerAscii(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s) {
    out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  return out;
}

void appendWarning(std::string *out, std::string_view msg) {
  if (!out) return;
  if (!out->empty()) out->append("; ");
  out->append(msg);
}

}  // namespace

const char *rendererModeName(RendererMode mode) {
  switch (mode) {
    case RendererMode::Gl:          return "gl";
    case RendererMode::GlTurbo:     return "gl-turbo";
    case RendererMode::Proxy:       return "proxy";
    case RendererMode::Vulkan:      return "vulkan";
    case RendererMode::VulkanClear: return "vulkan-clear";
  }
  return "vulkan";
}

Config parseConfigJson(std::string_view jsonText, std::string *warningOut) {
  if (warningOut) warningOut->clear();
  Config cfg;

  // Strip optional UTF-8 BOM.
  if (jsonText.size() >= 3 &&
      static_cast<unsigned char>(jsonText[0]) == 0xEF &&
      static_cast<unsigned char>(jsonText[1]) == 0xBB &&
      static_cast<unsigned char>(jsonText[2]) == 0xBF) {
    jsonText.remove_prefix(3);
  }

  JsonCursor cur{jsonText, 0};
  cur.skipWs();
  if (cur.eof()) {
    appendWarning(warningOut, "empty config, using defaults");
    return cfg;
  }
  if (!cur.consume('{')) {
    appendWarning(warningOut, "config root is not a JSON object, using defaults");
    return cfg;
  }

  Config parsed;
  if (!cur.consume('}')) {
    for (;;) {
      std::string key;
      if (!cur.parseString(key) || !cur.consume(':')) {
        appendWarning(warningOut, "malformed JSON config, using defaults");
        return cfg;
      }

      auto toggle = std::find_if(std::begin(toggles), std::end(toggles),
                                 [&](const Toggle &t) { return key == t.key; });
      if (toggle != std::end(toggles)) {
        if (!cur.parseBool(parsed.*toggle->field)) {
          appendWarning(warningOut, key + " must be a boolean");
          if (!cur.skipValue()) return cfg;
        }
      } else if (key == "turboCap") {
        std::string value;
        if (cur.parseString(value)) {
          if (std::find(std::begin(caps), std::end(caps), value) != std::end(caps)) parsed.turboCap = value;
          else appendWarning(warningOut, "unsupported turboCap");
        } else {
          appendWarning(warningOut, "turboCap must be a string");
          if (!cur.skipValue()) return cfg;
        }
      } else if (key == "renderer") {
        std::string val;
        if (!cur.parseString(val)) {
          appendWarning(warningOut, "'renderer' must be a string, using default 'vulkan'");
          if (!cur.skipValue()) return cfg;
        } else {
          const std::string lower = toLowerAscii(val);
          // Accept legacy choices without blocking migration of unrelated settings.
          if (lower != "vulkan" && lower != "gl" && lower != "gl-turbo" &&
              lower != "proxy" && lower != "vulkan-clear" && lower != "vulkan_clear") {
            appendWarning(warningOut, "unknown renderer '" + val + "', using Vulkan");
          }
        }
      } else if (key == "logFirstCallsPerSlot") {
        uint64_t val = 0;
        if (!cur.parseUint(val)) {
          appendWarning(warningOut, "'logFirstCallsPerSlot' must be a non-negative integer");
          if (!cur.skipValue()) return cfg;
        } else {
          parsed.logFirstCallsPerSlot =
              static_cast<uint32_t>(std::min<uint64_t>(val, kMaxFirstCallsPerSlot));
        }
      } else if (key == "readFrameItemCount") {
        bool val = false;
        if (!cur.parseBool(val)) {
          appendWarning(warningOut, "'readFrameItemCount' must be a boolean");
          if (!cur.skipValue()) return cfg;
        } else {
          parsed.readFrameItemCount = val;
        }
      } else if (key == "vulkanMaxTier") {
        uint64_t val = 3;
        if (!cur.parseUint(val)) {
          appendWarning(warningOut, "'vulkanMaxTier' must be an integer 1..3");
          if (!cur.skipValue()) return cfg;
        } else {
          parsed.vulkanMaxTier = static_cast<uint32_t>(std::clamp<uint64_t>(val, 1, 3));
        }
      } else if (key == "renderScale") {
        uint64_t val;
        if (cur.parseUint(val)) {
          parsed.renderScale = static_cast<int>(std::clamp<uint64_t>(val, boost::kMinAllowedRenderScale,
                                                                    boost::kMaxAllowedRenderScale));
        } else {
          appendWarning(warningOut, "'renderScale' must be an integer 50..100");
          if (!cur.skipValue()) return cfg;
        }
      } else if (key == "optEntityCullDist") {
        uint64_t val = 0;
        if (cur.parseUint(val)) {
          parsed.optEntityCullDist = static_cast<int>(std::clamp<uint64_t>(val, 0, 128));
        } else {
          appendWarning(warningOut, "'optEntityCullDist' must be an integer 0..128");
          if (!cur.skipValue()) return cfg;
        }
      } else if (key == "sharpening") {
        uint64_t val;
        if (cur.parseUint(val)) {
          parsed.sharpening = static_cast<int>(std::clamp<uint64_t>(val, boost::kMinSharpening,
                                                                    boost::kMaxSharpening));
        } else {
          appendWarning(warningOut, "'sharpening' must be an integer 0..100");
          if (!cur.skipValue()) return cfg;
        }
      } else {
        if (!cur.skipValue()) {
          appendWarning(warningOut, "malformed JSON value, using defaults");
          return cfg;
        }
      }

      if (cur.consume('}')) break;
      if (!cur.consume(',')) {
        appendWarning(warningOut, "malformed JSON object separator, using defaults");
        return cfg;
      }
    }
  }

  cur.skipWs();
  if (!cur.eof()) {
    appendWarning(warningOut, "trailing tokens after JSON object, using defaults");
    return cfg;
  }

  return parsed;
}

Config loadConfigFile(const std::filesystem::path &path, std::string *warningOut) {
  if (warningOut) warningOut->clear();
  std::ifstream in(path);
  if (!in.is_open()) {
    appendWarning(warningOut, "config file not found (" + path.string() + "), using default 'vulkan'");
    return Config{};
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  return parseConfigJson(ss.str(), warningOut);
}

static std::string serializeConfig(const Config &cfg) {
  std::ostringstream out;
  out << std::boolalpha
      << "{\n  \"$schema\": \"../config.schema.json\",\n"
      << "  \"renderer\": \"" << rendererModeName(cfg.renderer) << "\",\n"
      << "  \"turboCap\": \"" << cfg.turboCap << "\",\n";
  for (const auto &t : toggles) out << "  \"" << t.key << "\": " << cfg.*t.field << ",\n";
  out
      << "  \"optEntityCullDist\": " << cfg.optEntityCullDist << ",\n"
      << "  \"renderScale\": " << cfg.renderScale << ",\n"
      << "  \"sharpening\": " << cfg.sharpening << ",\n"
      << "  \"vulkanMaxTier\": " << cfg.vulkanMaxTier << ",\n"
      << "  \"logFirstCallsPerSlot\": " << cfg.logFirstCallsPerSlot << ",\n"
      << "  \"readFrameItemCount\": " << cfg.readFrameItemCount << "\n}\n";
  return out.str();
}

bool saveConfig(const std::filesystem::path &path, const Config &cfg) {
  if (path.empty()) return false;
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  if (ec) return false;
  auto tmp = path;
  tmp += ".tmp";
  std::ofstream out(tmp, std::ios::binary);
  out << serializeConfig(cfg);
  out.close();
  if (!out) return false;
  std::filesystem::rename(tmp, path, ec);
  return !ec;
}

Config loadSettings(const std::filesystem::path &path, const std::filesystem::path &dataDir,
                    std::string &warning) {
  warning.clear();
  if (path.empty() || dataDir.empty()) return {};
  std::error_code ec;
  const auto legacy = dataDir / "config.json";
  const auto marker = dataDir / "config.migrated";
  const bool installed = std::filesystem::exists(path, ec);
  if (ec) return loadConfigFile(path, &warning);
  const bool firstUpgrade = std::filesystem::exists(legacy, ec) &&
                            !std::filesystem::exists(marker, ec) && !ec;
  // An update can install the packaged defaults before the first run. Never
  // replace a launcher's edits, even if it saved the default values again.
  bool seeded = false;
  if (firstUpgrade && installed && !std::filesystem::exists(path.string() + ".backup", ec)) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream contents;
    contents << in.rdbuf();
    seeded = contents.str() == serializeConfig({});
  }
  Config cfg;
  if (installed && !seeded) {
    cfg = loadConfigFile(path, &warning);
  } else {
    if (firstUpgrade) {
      cfg = loadConfigFile(legacy, &warning);
      if (!warning.empty()) return cfg;
      if (std::filesystem::exists(dataDir / "boost.json", ec)) {
        cfg.renderScale = boost::loadBoostConfigFile(dataDir / "boost.json").renderScale;
      }
    }
    if (!saveConfig(path, cfg)) {
      warning = "Could not save config/config.json";
      return cfg;
    }
  }
  if (firstUpgrade && warning.empty()) {
    std::ofstream done(marker);
    done << "config/config.json\n";
    done.close();
    if (!done) warning = "Could not mark config migration complete";
  }
  return cfg;
}

}  // namespace wyvern

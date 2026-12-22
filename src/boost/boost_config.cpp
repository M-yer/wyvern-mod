#include "boost_config.hpp"

#include <algorithm>
#include <cctype>
#include <climits>
#include <cstdint>
#include <fstream>
#include <sstream>

namespace wyvern::boost {
namespace {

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
      const char c = src[pos++];
      if (c == '"') return true;
      if (static_cast<unsigned char>(c) < 0x20) return false;
      if (c == '\\') {
        if (pos >= src.size()) return false;
        const char esc = src[pos++];
        switch (esc) {
          case '"': out.push_back('"'); break;
          case '\\': out.push_back('\\'); break;
          case '/': out.push_back('/'); break;
          case 'b': out.push_back('\b'); break;
          case 'f': out.push_back('\f'); break;
          case 'n': out.push_back('\n'); break;
          case 'r': out.push_back('\r'); break;
          case 't': out.push_back('\t'); break;
          case 'u': {
            if (pos + 4 > src.size()) return false;
            unsigned code = 0;
            for (int i = 0; i < 4; ++i) {
              const char h = src[pos++];
              unsigned v = 0;
              if (h >= '0' && h <= '9') v = static_cast<unsigned>(h - '0');
              else if (h >= 'a' && h <= 'f') v = static_cast<unsigned>(h - 'a' + 10);
              else if (h >= 'A' && h <= 'F') v = static_cast<unsigned>(h - 'A' + 10);
              else return false;
              code = (code << 4) | v;
            }
            out.push_back(code < 0x80 ? static_cast<char>(code) : '?');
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

  bool parseInt(int &out) {
    skipWs();
    if (eof()) return false;
    const size_t saved = pos;
    bool neg = false;
    if (src[pos] == '-') {
      neg = true;
      ++pos;
    }
    if (eof() || !std::isdigit(static_cast<unsigned char>(src[pos]))) {
      pos = saved;
      return false;
    }
    int64_t acc = 0;
    if (src[pos] == '0') {
      ++pos;
      if (!eof() && std::isdigit(static_cast<unsigned char>(src[pos]))) {
        pos = saved;
        return false;
      }
    } else {
      while (!eof() && std::isdigit(static_cast<unsigned char>(src[pos]))) {
        const int digit = src[pos] - '0';
        if (acc < 1000000000LL) acc = acc * 10 + digit;
        ++pos;
      }
    }
    // Reject floating-point suffix when integer is expected.
    if (!eof() && (src[pos] == '.' || src[pos] == 'e' || src[pos] == 'E')) {
      pos = saved;
      return false;
    }
    const int64_t signedVal = neg ? -acc : acc;
    out = static_cast<int>(std::clamp<int64_t>(signedVal, INT_MIN, INT_MAX));
    return true;
  }

  bool skipNumber() {
    skipWs();
    const size_t start = pos;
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
    if (src.substr(pos).starts_with("true")) { pos += 4; return true; }
    if (src.substr(pos).starts_with("false")) { pos += 5; return true; }
    if (src.substr(pos).starts_with("null")) { pos += 4; return true; }
    return skipNumber();
  }
};

void appendWarning(std::string *out, std::string_view msg) {
  if (!out) return;
  if (!out->empty()) out->append("; ");
  out->append(msg);
}

BoostConfig normalizeConfig(BoostConfig cfg, std::string *warningOut) {
  if (cfg.renderScale < kMinAllowedRenderScale || cfg.renderScale > kMaxAllowedRenderScale) {
    appendWarning(warningOut, "renderScale clamped to [50, 100]");
    cfg.renderScale = std::clamp(cfg.renderScale, kMinAllowedRenderScale, kMaxAllowedRenderScale);
  }
  if (cfg.minScale < kMinAllowedRenderScale || cfg.minScale > cfg.renderScale) {
    appendWarning(warningOut, "minScale clamped to [50, renderScale]");
    cfg.minScale = std::clamp(cfg.minScale, kMinAllowedRenderScale, cfg.renderScale);
  }
  if (cfg.fpsCap < 0) {
    appendWarning(warningOut, "negative fpsCap treated as 0 (off)");
    cfg.fpsCap = 0;
  } else if (cfg.fpsCap > 0 && (cfg.fpsCap < kMinNonZeroFpsCap || cfg.fpsCap > kMaxFpsCap)) {
    appendWarning(warningOut, "fpsCap clamped to [15, 240]");
    cfg.fpsCap = std::clamp(cfg.fpsCap, kMinNonZeroFpsCap, kMaxFpsCap);
  }
  return cfg;
}

}  // namespace

BoostConfig parseBoostConfigJson(std::string_view jsonText, std::string *warningOut) {
  if (warningOut) warningOut->clear();
  const BoostConfig defaults{};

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
    appendWarning(warningOut, "empty boost.json, using defaults");
    return defaults;
  }
  if (!cur.consume('{')) {
    appendWarning(warningOut, "boost.json root is not a JSON object, using defaults");
    return defaults;
  }

  BoostConfig parsed{};
  if (!cur.consume('}')) {
    for (;;) {
      std::string key;
      if (!cur.parseString(key) || !cur.consume(':')) {
        appendWarning(warningOut, "malformed boost.json, using defaults");
        return defaults;
      }

      if (key == "renderScale") {
        int val = 0;
        if (!cur.parseInt(val)) {
          appendWarning(warningOut, "'renderScale' must be an integer");
          if (!cur.skipValue()) return defaults;
        } else {
          parsed.renderScale = val;
        }
      } else if (key == "minScale") {
        int val = 0;
        if (!cur.parseInt(val)) {
          appendWarning(warningOut, "'minScale' must be an integer");
          if (!cur.skipValue()) return defaults;
        } else {
          parsed.minScale = val;
        }
      } else if (key == "fpsCap") {
        int val = 0;
        bool bval = false;
        if (cur.parseInt(val)) {
          parsed.fpsCap = val;
        } else if (cur.parseBool(bval)) {
          parsed.fpsCap = bval ? kDefaultFpsCap : 0;
        } else {
          appendWarning(warningOut, "'fpsCap' must be an integer or boolean");
          if (!cur.skipValue()) return defaults;
        }
      } else if (key == "adaptive") {
        bool val = false;
        if (!cur.parseBool(val)) {
          appendWarning(warningOut, "'adaptive' must be a boolean");
          if (!cur.skipValue()) return defaults;
        } else {
          parsed.adaptive = val;
        }
      } else if (key == "adpf") {
        bool val = false;
        if (!cur.parseBool(val)) {
          appendWarning(warningOut, "'adpf' must be a boolean");
          if (!cur.skipValue()) return defaults;
        } else {
          parsed.adpf = val;
        }
      } else {
        if (!cur.skipValue()) {
          appendWarning(warningOut, "malformed JSON value in boost.json, using defaults");
          return defaults;
        }
      }

      if (cur.consume('}')) break;
      if (!cur.consume(',')) {
        appendWarning(warningOut, "malformed JSON separator in boost.json, using defaults");
        return defaults;
      }
    }
  }

  cur.skipWs();
  if (!cur.eof()) {
    appendWarning(warningOut, "trailing tokens in boost.json, using defaults");
    return defaults;
  }

  return normalizeConfig(parsed, warningOut);
}

std::string serializeBoostConfigJson(const BoostConfig &cfg) {
  std::ostringstream ss;
  ss << "{\n"
     << "  \"renderScale\": " << cfg.renderScale << ",\n"
     << "  \"adaptive\": " << (cfg.adaptive ? "true" : "false") << ",\n"
     << "  \"minScale\": " << cfg.minScale << ",\n"
     << "  \"fpsCap\": " << cfg.fpsCap << ",\n"
     << "  \"adpf\": " << (cfg.adpf ? "true" : "false") << "\n"
     << "}\n";
  return ss.str();
}

std::filesystem::path resolveBoostConfigPath(std::string_view configDir) {
  if (configDir.empty()) return {};
  std::filesystem::path base(configDir);
  // Strip trailing slashes for consistent filename comparison.
  while (!base.empty() && base.filename().empty() && base.has_parent_path() && base != base.parent_path()) {
    base = base.parent_path();
  }
  if (base.filename() == "boost.json") {
    return base;
  }
  if (base.filename() == "data") {
    return base / "boost.json";
  }
  return base / "data" / "boost.json";
}

BoostConfig loadBoostConfigFile(const std::filesystem::path &path, std::string *warningOut) {
  if (warningOut) warningOut->clear();
  if (path.empty()) {
    appendWarning(warningOut, "no configDir supplied, using defaults");
    return BoostConfig{};
  }
  std::ifstream in(path);
  if (!in.is_open()) {
    appendWarning(warningOut, "config file not found (" + path.string() + "), using defaults");
    return BoostConfig{};
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  return parseBoostConfigJson(ss.str(), warningOut);
}

}  // namespace wyvern::boost

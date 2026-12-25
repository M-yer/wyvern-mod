#include "menu.hpp"
#include "boost/render_scale.hpp"
#include "i18n.hpp"
#include "loader/fps_overlay.hpp"
#include "loader/metrics.hpp"
#include "loader/log.hpp"
#include "opt/game_opt.hpp"

#include <pl/ModMenu.hpp>
#include <charconv>
#include <ranges>

// Older preloaders don't export V2. Keep the native renderer loadable there.
namespace pl::modmenu {
bool registerModule(const ModuleInfo &) __attribute__((weak));
void unregisterModule(std::string_view) __attribute__((weak));
bool setConfigSchemaJson(std::string_view, std::string_view) __attribute__((weak));
}

namespace wyvern {
namespace {
namespace mm = pl::modmenu;
using Type = mm::ConfigControlTypeV2;
constexpr auto id = "wyvern.main";

auto menuToggles() {
  return toggles | std::views::filter([](const Toggle &t) {
    return !std::string_view(t.key).starts_with("turbo");
  });
}

struct Mode { RendererMode mode; const char *label; };
constexpr Mode modes[] = {
    {RendererMode::Gl, "Normal GL"}, {RendererMode::GlTurbo, "GL Turbo"}, {RendererMode::Proxy, "Proxy"},
    {RendererMode::VulkanClear, "Vulkan test pattern"}, {RendererMode::Vulkan, "Vulkan"}};

// snapshot() carries the English tier suffix used in exported logs. Localize
// only the suffix for the menu, leaving the exported snapshot untouched.
std::string displayVulkan(std::string text) {
  if (text == "Unavailable") return i18n::tr("Unavailable");
  if (const auto pos = text.find(" (active tier "); pos != std::string::npos && text.ends_with(")")) {
    const auto number = text.substr(pos + 14, text.size() - pos - 15);
    return text.substr(0, pos) + i18n::tr(" (active tier ") + number + i18n::tr(")");
  }
  if (const auto pos = text.find(" (API tier "); pos != std::string::npos && text.ends_with(", inactive)")) {
    const auto number = text.substr(pos + 11, text.size() - pos - 22);
    return text.substr(0, pos) + i18n::tr(" (API tier ") + number + i18n::tr(", inactive)");
  }
  return text;
}

mm::ConfigNodeV2 row(std::string key, std::string title, Type type, std::string section = {}) {
  mm::ConfigNodeV2 n;
  n.id = key;
  if (type != Type::Info) n.key = key;
  n.type = type;
  n.category = "main";
  n.title = std::move(title);
  n.section = section.empty() ? i18n::tr("Settings") : std::move(section);
  return n;
}

bool apply(Config &cfg, std::string_view key, std::string_view value) {
  for (const auto &t : menuToggles()) {
    if (key != t.key) continue;
    if (value == "true" || value == "1") cfg.*t.field = true;
    else if (value == "false" || value == "0") cfg.*t.field = false;
    else return false;
    return true;
  }
  if (value.empty()) return false;
  int number = 0;
  auto result = std::from_chars(value.data(), value.data() + value.size(), number);
  if (result.ec != std::errc{} || result.ptr != value.data() + value.size()) return false;
  if (key == "renderScale" && number >= 50 && number <= 100) cfg.renderScale = number;
  else if (key == "vulkanMaxTier" && number >= 1 && number <= 3) cfg.vulkanMaxTier = number;
  else if (key == "optEntityCullDist" && number >= 0 && number <= 128) cfg.optEntityCullDist = number;
  else return false;
  return true;
}
}  // namespace

status::Snapshot Menu::snapshot() const {
  auto live = status::snapshot();
  if (live.gpu == "Unknown") live.gpu = device.gpu;
  if (live.vulkan == "Unavailable") live.vulkan = device.vulkan;
  if (live.tier) live.vulkan += " (active tier " + std::to_string(live.tier) + ")";
  else if (device.tier) live.vulkan += " (API tier " + std::to_string(device.tier) + ", inactive)";
  return live;
}

bool Menu::publish() {
  mm::ConfigSchemaBuilder schema;
  schema.category("main", "Wyvern").defaultCategory("main");
  if (safeMode.active) {
    schema.node(row("safeModeBanner", formatSafeModeBanner(safeMode, i18n::chinese()), Type::Info,
                    i18n::tr("Safe mode")));
    if (safeMode.canRestore) {
      auto restore = row("restorePrevious", i18n::tr("Restore previous settings"), Type::Button,
                         i18n::tr("Safe mode"));
      restore.description = i18n::tr("Restores the settings saved before safe mode. Restart Minecraft to apply.");
      schema.node(std::move(restore));
    }
  }
  schema.node(row("renderer", i18n::tr("Renderer: Vulkan"), Type::Info));

  for (const auto &t : menuToggles()) {
    const std::string_view k(t.key);
    const bool isOpt = k.starts_with("opt");
    auto n = row(t.key, i18n::tr(t.title), Type::Toggle,
                 isOpt ? i18n::tr("Optimizations") : i18n::tr("Settings"));
    if (k == "showFps") {
      n.description = i18n::tr("Draws an on-screen FPS readout in the top-left corner. Applies live.");
    } else if (k == "vulkanStrict") {
      n.description = i18n::tr("Log Vulkan failures and report renderer failure to Minecraft without switching to GL. Restart to apply.");
    } else if (k == "uncapFps") {
      n.description = i18n::tr("Renders past the display refresh rate. Uses more battery and heat. Restart to apply.");
    } else if (k == "optTerrainMasks") {
      n.description = i18n::tr("Uses a self-calibrated lookup table for terrain layer masks. Identical appearance; applies live.");
    } else if (k == "optMaterialCache") {
      n.description = i18n::tr("Caches repeated terrain material map lookups. Identical appearance; applies live.");
    } else if (k == "optChunkSort") {
      n.description = i18n::tr("Pre-extracts chunk sort keys before sorting to cut CPU cache misses. Applies live.");
    } else if (k == "optHideParticles") {
      n.description = i18n::tr("Skips particle render stages to save CPU and GPU work. Applies live.");
    } else if (k == "optHideClouds") {
      n.description = i18n::tr("Skips cloud rendering. Applies live.");
    } else if (k == "optHideWeather") {
      n.description = i18n::tr("Skips rain and snow precipitation stages. Applies live.");
    } else if (k == "optHideShadows") {
      n.description = i18n::tr("Skips entity drop-shadow rendering. Applies live.");
    } else if (k == "optPauseTexAnim") {
      n.description = i18n::tr("Pauses animated block texture uploads (water, lava, fire). Applies live.");
    }
    n.defaultValue = Config{}.*t.field ? "true" : "false";
    n.currentValue = pending.*t.field ? "true" : "false";
    n.hasCurrentValue = true;
    schema.node(std::move(n));
  }
  auto slider = [&](const char *key, std::string title, int value, int initial, int min, int max,
                    const char *section = nullptr) {
    auto n = row(key, std::move(title), Type::SliderInt,
                 i18n::tr(section ? section : "Settings"));
    n.defaultValue = std::to_string(initial);
    n.currentValue = std::to_string(value);
    n.hasCurrentValue = true;
    n.minValue = std::to_string(min);
    n.maxValue = std::to_string(max);
    n.step = "1";
    return n;
  };
  auto cull = slider("optEntityCullDist", i18n::tr("Entity cull distance"), pending.optEntityCullDist, 0, 0, 128,
                     "Optimizations");
  cull.unit = i18n::tr(" blocks");
  cull.description = i18n::tr("Skips rendering distant entities and block entities beyond this distance (0 = off). Applies live.");
  schema.node(std::move(cull));
  auto scale = slider("renderScale", i18n::tr("Render scale"), pending.renderScale, 100, 50, 100);
  scale.unit = "%";
  scale.description = i18n::tr("Applies live when moved in a world (game always starts at 100%). Requires Boost.");
  schema.node(std::move(scale));
  schema.node(slider("vulkanMaxTier", i18n::tr("Max Vulkan tier"), pending.vulkanMaxTier, 3, 1, 3));

  const auto live = snapshot();
  const bool chinese = i18n::chinese();
  for (const auto &option : modes) {
    if (option.mode == live.mode)
      schema.node(row("active", i18n::tr("Active renderer: ") + i18n::tr(option.label), Type::Info,
                      i18n::tr("Live status")));
  }
  schema.node(row("gpu", i18n::tr("GPU: ") + i18n::tr(live.gpu), Type::Info, i18n::tr("Live status")));
  schema.node(row("vk", i18n::tr("Vulkan: ") + displayVulkan(live.vulkan), Type::Info, i18n::tr("Live status")));
  schema.node(row("fps", i18n::tr("FPS: ") + fps.summary(chinese), Type::Info, i18n::tr("Live status")));
  schema.node(row("measurement", metrics::summary(true, chinese), Type::Info, i18n::tr("Live status")));
  // Long compiler errors can exceed V2's title limit. Keep the full text in the export.
  auto error = live.error;
  if (error.size() > 300) {
    size_t end = 300;
    while (end && (static_cast<unsigned char>(error[end]) & 0xc0) == 0x80) --end;
    error.resize(end);
    error += "…";
  }
  schema.node(row("error", i18n::tr("Last error: ") + (error.empty() ? i18n::tr("None") : error), Type::Info,
                  i18n::tr("Live status")));
  auto save = row("saveLog", i18n::tr("Save log to Downloads"), Type::Button, i18n::tr("Diagnostics"));
  save.disabled = exportPending;
  schema.node(std::move(save));
  if (!message.empty()) schema.node(row("result", message, Type::Info, i18n::tr("Diagnostics")));
  return mm::setConfigSchemaJson(id, schema.toJson());
}

void Menu::change(std::string_view key, std::string_view value) {
  std::lock_guard lock(mutex);
  if (!running) return;
  if (key == "saveLog") {
    if (exportPending) return;
    exportPending = true;
    message = i18n::tr("Saving log…");
    wake.notify_one();
  } else if (key == "restorePrevious") {
    Config restored;
    if (restorePreviousSettings(configPath, dataDir, restored)) {
      pending = restored;
      fps_overlay::setEnabled(restored.showFps);
      opt::applyConfig(restored);
      safeMode.canRestore = false;
      safeMode.restored = true;
      message = i18n::tr("Previous settings restored. Restart Minecraft to apply.");
      logInfo("safemode: restored previous settings from config/previous.json");
    } else {
      message = i18n::tr("Could not restore previous settings.");
      logWarn("safemode: failed to restore previous settings");
    }
  } else {
    auto next = pending;
    if (!apply(next, key, value)) return;
    if (saveConfig(configPath, next)) {
      pending = next;
      if (safeMode.active) clearLaunchMarker(dataDir);
      if (key == "renderScale") {
        boost::renderScaleSetTarget(next.renderScale);
      } else if (key == "showFps") {
        fps_overlay::setEnabled(next.showFps);
      } else if (key.starts_with("opt")) {
        opt::applyConfig(next);
      }
    } else {
      logError("Cannot save settings. Previous settings kept.");
    }
  }
  publish();
}

void Menu::notifySafeMode(const SafeModeState &state, const Config &resetConfig) {
  std::lock_guard lock(mutex);
  if (!running) return;
  safeMode = state;
  pending = resetConfig;
  fps_overlay::setEnabled(resetConfig.showFps);
  opt::applyConfig(resetConfig);
  publish();
}

void Menu::run() {
  using Clock = std::chrono::steady_clock;
  auto last = Clock::now();
  auto count = status::frames.load();
  auto info = probeDevice();
  std::unique_lock lock(mutex);
  device = std::move(info);
  while (running) {
    const auto now = Clock::now();
    if (now - last >= std::chrono::seconds(1)) {
      const auto current = status::frames.load();
      fps.sample(current - count, std::chrono::duration<double>(now - last).count());
      count = current;
      last = now;
    }
    if (exportPending) {
      auto live = snapshot();
      lock.unlock();
      auto result = saveLog(dataDir, downloads, device, live, fps, i18n::chinese());
      lock.lock();
      if (!running) break;
      message = std::move(result);
      exportPending = false;
    }
    publish();
    wake.wait_until(lock, last + std::chrono::seconds(1), [this] { return !running || exportPending; });
  }
}

bool Menu::start(const std::string &modId, const Config &startup, const std::filesystem::path &config,
                 const std::filesystem::path &data, SafeModeState initialSafeMode) {
  std::lock_guard lock(mutex);
  if (running) return true;
  if (!mm::registerModule || !mm::unregisterModule || !mm::setConfigSchemaJson) return false;
  configPath = config;
  dataDir = data;
  pending = startup;
  fps_overlay::setEnabled(startup.showFps);
  safeMode = std::move(initialSafeMode);
  fps = {};
  device = {};
  exportPending = false;
  message.clear();
  if (!mm::ModuleBuilder(id, "Wyvern")
           .modId(modId).description(i18n::tr("Renderer, Boost and diagnostics"))
           .defaultEnabled(true).hideInHudEditor()
           .onConfigChanged([this](std::string_view, std::string_view key, std::string_view value) {
             change(key, value);
           }).registerModule()) return false;
  if (!publish()) {
    mm::unregisterModule(id);
    return false;
  }
  running = true;
  worker = std::thread(&Menu::run, this);
  return true;
}

void Menu::stop() {
  {
    std::lock_guard lock(mutex);
    if (!running) return;
    running = false;
    wake.notify_one();
  }
  mm::unregisterModule(id);
  worker.join();
}

}  // namespace wyvern

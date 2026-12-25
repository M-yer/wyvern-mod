#include "i18n.hpp"
#include "loader/diagnostics.hpp"
#include "loader/metrics.hpp"
#include "safemode.hpp"

#include <cassert>
#include <iostream>
#include <string>

using namespace wyvern;

int main() {
  if (i18n::chinese()) {
    assert(i18n::tr("Show FPS") == "显示 FPS");
    assert(i18n::tr("Unknown") == "未知");
    assert(i18n::tr("not a translated string") == "not a translated string");

    metrics::reset(false);
    assert(metrics::summary(true, true) == "测量已关闭");
    metrics::reset(true);
    assert(metrics::summary(true, true) == "60 秒测量等待帧");

    FpsStats fps;
    assert(fps.summary(true) == "等待帧");
    fps.sample(60, 1);
    assert(fps.summary(true).find("当前") != std::string::npos);

    Device device;
    assert(saveLog({}, {}, device, {}, fps, true) == "没有模组数据目录，日志未保存。");

    SafeModeState state;
    state.active = true;
    state.reason = "previous launch did not start cleanly; active: boost";
    const auto banner = formatSafeModeBanner(state, true);
    assert(banner.find("安全模式：上次启动失败") != std::string::npos);
    assert(banner.find("上次启动未正常完成") != std::string::npos);
    state.watchdogTriggered = true;
    state.reason = "FPS 0 for 10s; active: gl-turbo";
    assert(formatSafeModeBanner(state, true).find("FPS 持续为 0 达 10 秒") != std::string::npos);
    state.restored = true;
    assert(formatSafeModeBanner(state, true) == "已恢复上一次的设置。重启 Minecraft 后生效。");
  } else {
    assert(i18n::tr("Show FPS") == "Show FPS");
    assert(i18n::tr("Unknown") == "Unknown");

    metrics::reset(false);
    assert(metrics::summary(true) == "Measurement off");
    FpsStats fps;
    assert(fps.summary() == "Waiting for frames");

    SafeModeState state;
    state.restored = true;
    assert(formatSafeModeBanner(state) == "Previous settings restored. Restart Minecraft to apply.");
  }
  std::cout << (i18n::chinese() ? "[PASS] Simplified Chinese UI strings" : "[PASS] English UI strings") << '\n';
}

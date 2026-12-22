#pragma once

#include "loader/diagnostics.hpp"
#include "safemode.hpp"

#include <condition_variable>
#include <thread>

namespace wyvern {

class Menu {
public:
  explicit Menu(std::filesystem::path downloads = "/sdcard/Download") : downloads(std::move(downloads)) {}
  bool start(const std::string &modId, const Config &startup, const std::filesystem::path &config,
             const std::filesystem::path &data, SafeModeState initialSafeMode = {});
  void notifySafeMode(const SafeModeState &state, const Config &resetConfig);
  void stop();
  ~Menu() { stop(); }

private:
  void change(std::string_view key, std::string_view value);
  void run();
  bool publish();
  status::Snapshot snapshot() const;

  std::mutex mutex;
  std::condition_variable wake;
  std::thread worker;
  bool running = false;
  bool exportPending = false;
  const std::filesystem::path downloads;
  std::filesystem::path configPath, dataDir;
  Config pending;
  SafeModeState safeMode;
  FpsStats fps;
  Device device;
  std::string message;
};

}  // namespace wyvern

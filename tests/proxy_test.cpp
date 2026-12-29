#include "loader/config.hpp"
#include "proxy/frame_probe.hpp"
#include "proxy/proxy_stats.hpp"
#include "proxy/thunk_table.hpp"

#include <array>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

#define CHECK(expr)                                                            \
  do {                                                                         \
    if (!(expr)) {                                                             \
      std::fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #expr);  \
      std::exit(1);                                                            \
    }                                                                          \
  } while (0)

void testConfigParsing() {
  using namespace wyvern;
  std::string warn;

  // Defaults on empty object.
  {
    Config c = parseConfigJson("{}", &warn);
    CHECK(c.renderer == RendererMode::Vulkan);
    CHECK(!c.showFps && !c.strictVulkan && !c.measure && !c.uncapFps && c.turboCap == "off" && !c.turboHeat && !c.turboUpscale && !c.turboFoveation && !c.turboInvalidate);
    CHECK(c.logFirstCallsPerSlot == 3);
    CHECK(c.readFrameItemCount == false);
    CHECK(warn.empty());
  }

  // Explicit modes + case insensitivity + extra nested keys.
  {
    Config c = parseConfigJson(
        R"({"other":{"nested":[1,2,3],"flag":null},"renderer":"gl","logFirstCallsPerSlot":7,"readFrameItemCount":true})",
        &warn);
    CHECK(c.renderer == RendererMode::Vulkan);
    CHECK(c.logFirstCallsPerSlot == 7);
    CHECK(c.readFrameItemCount == true);
    CHECK(warn.empty());
  }
  {
    Config c = parseConfigJson(R"({"renderer":"VULKAN","logFirstCallsPerSlot":999,"vulkanMaxTier":2,"boost":false,"strictVulkan":false})", &warn);
    CHECK(c.renderer == RendererMode::Vulkan);
    CHECK(c.logFirstCallsPerSlot == 64);  // clamped
    CHECK(c.vulkanMaxTier == 2);
    CHECK(c.boostEnabled == false);
    CHECK(!c.strictVulkan);
    CHECK(c.readFrameItemCount == false);
    CHECK(warn.empty());
  }
  {
    Config c = parseConfigJson(R"({"renderer":"vulkan-clear","vulkanMaxTier":99})", &warn);
    CHECK(c.renderer == RendererMode::Vulkan);
    CHECK(std::string(rendererModeName(c.renderer)) == "vulkan");
    CHECK(c.vulkanMaxTier == 3);  // clamped
    CHECK(c.boostEnabled == true);
    CHECK(warn.empty());
  }
  {
    // UTF-8 BOM + whitespace + Proxy mixed case.
    std::string bom = "\xEF\xBB\xBF \n\t { \"renderer\" : \"Proxy\" , \"logFirstCallsPerSlot\" : 0 } \n";
    Config c = parseConfigJson(bom, &warn);
    CHECK(c.renderer == RendererMode::Vulkan);
    CHECK(c.logFirstCallsPerSlot == 0);
    CHECK(warn.empty());
  }

  CHECK(parseConfigJson(R"({"renderer":"gl-turbo"})").renderer == RendererMode::Vulkan);
  CHECK(parseConfigJson(R"({"renderer":false,"measure":true})").measure);

  // Unknown renderer falls back to Vulkan with warning.
  {
    Config c = parseConfigJson(R"({"renderer":"metal"})", &warn);
    CHECK(c.renderer == RendererMode::Vulkan);
    CHECK(!warn.empty());
  }

  // Malformed JSON falls back to defaults with warning.
  {
    Config c = parseConfigJson(R"({"renderer":"gl", broken)", &warn);
    CHECK(c.renderer == RendererMode::Vulkan);
    CHECK(!warn.empty());
  }
  {
    Config c = parseConfigJson(R"(["not","an","object"])", &warn);
    CHECK(c.renderer == RendererMode::Vulkan);
    CHECK(!warn.empty());
  }
  {
    Config c = parseConfigJson(R"({"renderer":"gl"} trailing)", &warn);
    CHECK(c.renderer == RendererMode::Vulkan);
    CHECK(!warn.empty());
  }

  // Missing file defaults to Vulkan with warning.
  {
    Config c = loadConfigFile("/nonexistent/wyvern/data/config.json", &warn);
    CHECK(c.renderer == RendererMode::Vulkan);
    CHECK(!warn.empty());
  }

  // Round-trip file load.
  {
    const auto tmpPath = std::filesystem::path("scripts/.build/test_config.json");
    std::filesystem::create_directories(tmpPath.parent_path());
    {
      std::ofstream out(tmpPath);
      out << R"({"renderer":"vulkan","logFirstCallsPerSlot":5,"readFrameItemCount":false})";
    }
    Config c = loadConfigFile(tmpPath, &warn);
    std::filesystem::remove(tmpPath);
    CHECK(c.renderer == RendererMode::Vulkan);
    CHECK(c.logFirstCallsPerSlot == 5);
    CHECK(c.readFrameItemCount == false);
    CHECK(warn.empty());
  }

  namespace fs = std::filesystem;
  const fs::path root = "scripts/.build/config-test";
  const auto path = root / "config/config.json";
  const auto data = root / "data";
  fs::remove_all(root);
  fs::create_directories(data);
  CHECK(loadSettings(path, data, warn).renderer == RendererMode::Vulkan);
  CHECK(warn.empty() && fs::exists(path));
  CHECK(loadConfigFile(path).boostEnabled && loadConfigFile(path).renderScale == 100);
  CHECK(loadConfigFile(path).sharpening == 0);
  CHECK(parseConfigJson(R"({"renderScale":0})").renderScale == 50);
  CHECK(parseConfigJson(R"({"renderScale":101})").renderScale == 100);
  CHECK(parseConfigJson(R"({"sharpening":0})").sharpening == 0);
  CHECK(parseConfigJson(R"({"sharpening":45})").sharpening == 45);
  CHECK(parseConfigJson(R"({"sharpening":200})").sharpening == 100);
  fs::copy_file("config/config.json", path, fs::copy_options::overwrite_existing);
  std::ofstream(data / "config.json") << R"({"renderer":"proxy","boost":false,"readFrameItemCount":true})";
  std::ofstream(data / "boost.json") << R"({"renderScale":65})";
  Config migrated = loadSettings(path, data, warn);
  CHECK(warn.empty() && migrated.renderer == RendererMode::Vulkan && migrated.renderScale == 65);
  CHECK(!migrated.boostEnabled && loadConfigFile(path).readFrameItemCount);
  CHECK(saveConfig(path, {}));
  CHECK(loadSettings(path, data, warn).renderer == RendererMode::Vulkan);
  fs::remove(data / "config.migrated");
  std::ofstream(path) << R"({"renderer":"vulkan-clear"})";
  CHECK(loadSettings(path, data, warn).renderer == RendererMode::Vulkan);
  fs::remove_all(root);

  std::printf("[PASS] testConfigParsing\n");
}

struct MockVtableStorage {
  void *header[wyvern::kVtableHeaderWords]{};
  void *slots[wyvern::kRendererSlotCount]{};
};

struct MockRenderer {
  void *const *vptr;
  uint64_t magic;
};

int gLastMockSlot = -1;
const void *gLastMockSelf = nullptr;

template <size_t Slot>
int mockRealSlot(void *self) {
  gLastMockSlot = static_cast<int>(Slot);
  gLastMockSelf = self;
  return static_cast<int>(Slot + 100);
}

template <size_t Slot>
int mockThunkSlot(void *self) {
  gLastMockSlot = static_cast<int>(Slot + 1000);
  gLastMockSelf = self;
  return static_cast<int>(Slot + 200);
}

template <size_t... Is>
void fillMockTables(MockVtableStorage &realStorage,
                    std::array<void *, wyvern::kRendererSlotCount> &thunks,
                    std::index_sequence<Is...>) {
  ((realStorage.slots[Is] = reinterpret_cast<void *>(&mockRealSlot<Is>)), ...);
  ((thunks[Is] = reinterpret_cast<void *>(&mockThunkSlot<Is>)), ...);
}

void testThunkTableGeneration() {
  using namespace wyvern;

  MockVtableStorage realStorage{};
  realStorage.header[0] = reinterpret_cast<void *>(static_cast<uintptr_t>(0x0));
  realStorage.header[1] = reinterpret_cast<void *>(static_cast<uintptr_t>(0x12345678));

  std::array<void *, kRendererSlotCount> thunks{};
  fillMockTables(realStorage, thunks, std::make_index_sequence<kRendererSlotCount>{});

  ProxyVtableLayout proxyLayout{};
  VtableValidation validCheck{
      .expectedFlip = realStorage.slots[kFlipSlot],
      .expectedSubmit = realStorage.slots[kSubmitSlot],
  };

  CHECK(buildProxyVtable(proxyLayout, realStorage.slots, thunks.data(),
                         kRendererSlotCount, validCheck));

  // Itanium ABI header words copied to vptr[-2] and vptr[-1].
  void *const *proxyVptr = proxyLayout.vptr();
  CHECK(proxyVptr[-2] == realStorage.header[0]);
  CHECK(proxyVptr[-1] == realStorage.header[1]);

  // All 59 slots match the generated thunk table.
  for (size_t i = 0; i < kRendererSlotCount; ++i) {
    CHECK(proxyVptr[i] == thunks[i]);
  }

  // In-place vptr swap keeps object address identical and routes calls through thunks.
  MockRenderer obj{realStorage.slots, 0xCAFEBABEULL};
  const void *originalAddr = &obj;
  CHECK(readObjectVptr(&obj) == realStorage.slots);
  CHECK(writeObjectVptr(&obj, proxyVptr));
  CHECK(&obj == originalAddr);
  CHECK(obj.magic == 0xCAFEBABEULL);
  CHECK(readObjectVptr(&obj) == proxyVptr);

  using SlotFn = int (*)(void *);
  int r1 = reinterpret_cast<SlotFn>(readObjectVptr(&obj)[kSubmitSlot])(&obj);
  CHECK(r1 == static_cast<int>(kSubmitSlot + 200));
  CHECK(gLastMockSlot == static_cast<int>(kSubmitSlot + 1000));
  CHECK(gLastMockSelf == originalAddr);

  // Restore original vptr and verify direct dispatch returns.
  CHECK(writeObjectVptr(&obj, realStorage.slots));
  int r2 = reinterpret_cast<SlotFn>(readObjectVptr(&obj)[kFlipSlot])(&obj);
  CHECK(r2 == static_cast<int>(kFlipSlot + 100));
  CHECK(gLastMockSlot == static_cast<int>(kFlipSlot));
  CHECK(gLastMockSelf == originalAddr);

  // Negative validation cases.
  CHECK(!buildProxyVtable(proxyLayout, nullptr, thunks.data()));
  CHECK(!buildProxyVtable(proxyLayout, realStorage.slots, nullptr));
  CHECK(!buildProxyVtable(proxyLayout, realStorage.slots, thunks.data(), 58));

  VtableValidation badFlip{
      .expectedFlip = realStorage.slots[0],
      .expectedSubmit = realStorage.slots[kSubmitSlot],
  };
  CHECK(!buildProxyVtable(proxyLayout, realStorage.slots, thunks.data(),
                          kRendererSlotCount, badFlip));

  // Duplicate thunk rejected.
  auto dupThunks = thunks;
  dupThunks[58] = dupThunks[0];
  CHECK(!buildProxyVtable(proxyLayout, realStorage.slots, dupThunks.data()));

  // Null thunk rejected.
  auto nullThunks = thunks;
  nullThunks[25] = nullptr;
  CHECK(!buildProxyVtable(proxyLayout, realStorage.slots, nullThunks.data()));

  std::printf("[PASS] testThunkTableGeneration\n");
}

void testStatsAndGuardedFrameProbe() {
  using namespace wyvern;

  // Guarded frame probe defaults OFF.
  const FrameOffsetTable defaultTable = makeFrameOffsetTable(false);
  CHECK(!defaultTable.enabled);
  std::vector<uint8_t> fakeFrame(64, 0);
  CHECK(!tryReadFrameRenderItemCount(defaultTable, fakeFrame.data()).has_value());

  // When enabled with a test offset, reads valid value and rejects implausible / null.
  FrameOffsetTable enabledTable{};
  enabledTable.enabled = true;
  enabledTable.numRenderItemsOffset = 16;
  enabledTable.maxPlausibleItems = 65536;
  uint32_t count = 1234;
  std::memcpy(fakeFrame.data() + 16, &count, sizeof(count));
  auto readVal = tryReadFrameRenderItemCount(enabledTable, fakeFrame.data());
  CHECK(readVal.has_value() && *readVal == 1234);

  uint32_t garbage = 999999;
  std::memcpy(fakeFrame.data() + 16, &garbage, sizeof(garbage));
  CHECK(!tryReadFrameRenderItemCount(enabledTable, fakeFrame.data()).has_value());
  CHECK(!tryReadFrameRenderItemCount(enabledTable, nullptr).has_value());
  CHECK(!tryReadFrameRenderItemCount(enabledTable, reinterpret_cast<const void *>(0x1234)).has_value());

  // Rate-limiting (first N calls per slot) + per-second period aggregation.
  ProxyStats stats;
  stats.reset(/*firstCallsToLog=*/2, /*itemProbeEnabled=*/true, /*startNs=*/1'000'000'000LL);

  CHECK(stats.recordCall(kSubmitSlot, 100) == 1);
  CHECK(stats.recordCall(kSubmitSlot, 200) == 2);
  CHECK(stats.recordCall(kSubmitSlot, 300) == 0);  // capped after 2
  CHECK(stats.recordCall(kFlipSlot) == 1);
  CHECK(stats.recordCall(27) == 1);

  PeriodSnapshot snap{};
  CHECK(!stats.tryTakePeriod(1'500'000'000LL, 1'000'000'000LL, snap));
  CHECK(stats.tryTakePeriod(2'000'000'000LL, 1'000'000'000LL, snap));
  CHECK(snap.elapsedMs == 1000);
  CHECK(snap.frames == 1);
  CHECK(snap.submits == 3);
  CHECK(snap.totalCalls == 5);
  CHECK(snap.renderItemsSamples == 3);
  CHECK(snap.renderItemsSum == 600);
  CHECK(snap.lastRenderItems == 300);
  CHECK(snap.slotCalls[27] == 1);

  const std::string line = ProxyStats::formatSnapshot(snap);
  CHECK(line.find("frames=1") != std::string::npos);
  CHECK(line.find("submits=3") != std::string::npos);
  CHECK(line.find("items_avg=200") != std::string::npos);
  CHECK(line.find("items_last=300") != std::string::npos);
  CHECK(line.find("27:1") != std::string::npos);

  // Next window starts fresh from zero.
  PeriodSnapshot snap2{};
  CHECK(stats.tryTakePeriod(3'000'000'000LL, 1'000'000'000LL, snap2));
  CHECK(snap2.totalCalls == 0);
  CHECK(snap2.frames == 0);
  CHECK(snap2.submits == 0);

  std::printf("[PASS] testStatsAndGuardedFrameProbe\n");
}

}  // namespace

int main() {
  testConfigParsing();
  testThunkTableGeneration();
  testStatsAndGuardedFrameProbe();
  std::printf("ALL WYVERN HOST UNIT TESTS PASSED.\n");
  return 0;
}

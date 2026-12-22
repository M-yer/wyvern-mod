#include "boost_config.hpp"
#include "quality_ladder.hpp"
#include "render_scale_math.hpp"
#include "upscaler.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>

namespace {

using namespace wyvern::boost;

int gFailures = 0;

void check(bool cond, const char *expr, int line) {
  if (!cond) {
    std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
    ++gFailures;
  }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

void testConfigDefaultsAndValid() {
  std::string warn;
  const BoostConfig d = parseBoostConfigJson("{}", &warn);
  CHECK(d.renderScale == 100);
  CHECK(d.adaptive == true);
  CHECK(d.minScale == 55);
  CHECK(d.fpsCap == 60);
  CHECK(d.adpf == true);
  CHECK(warn.empty());

  const std::string full =
      "{\n"
      "  \"renderScale\": 80,\n"
      "  \"adaptive\": false,\n"
      "  \"minScale\": 60,\n"
      "  \"fpsCap\": 0,\n"
      "  \"adpf\": false,\n"
      "  \"extraUnknown\": [1, {\"nested\": true}, \"str\"]\n"
      "}\n";
  const BoostConfig c = parseBoostConfigJson(full, &warn);
  CHECK(c.renderScale == 80);
  CHECK(c.adaptive == false);
  CHECK(c.minScale == 60);
  CHECK(c.fpsCap == 0);
  CHECK(c.adpf == false);
  CHECK(warn.empty());

  // Round-trip serialization.
  const std::string ser = serializeBoostConfigJson(c);
  const BoostConfig rt = parseBoostConfigJson(ser, &warn);
  CHECK(rt.renderScale == c.renderScale);
  CHECK(rt.adaptive == c.adaptive);
  CHECK(rt.minScale == c.minScale);
  CHECK(rt.fpsCap == c.fpsCap);
  CHECK(rt.adpf == c.adpf);
  CHECK(warn.empty());
}

void testConfigClampingAndErrors() {
  std::string warn;
  // UTF-8 BOM + out-of-range values.
  const std::string bomJson =
      "\xEF\xBB\xBF{\"renderScale\": 30, \"minScale\": 90, \"fpsCap\": 500}";
  const BoostConfig c1 = parseBoostConfigJson(bomJson, &warn);
  CHECK(c1.renderScale == 50);
  CHECK(c1.minScale == 50);  // clamped to renderScale (50)
  CHECK(c1.fpsCap == 240);
  CHECK(!warn.empty());

  // High renderScale + negative fpsCap.
  const BoostConfig c2 = parseBoostConfigJson("{\"renderScale\": 150, \"minScale\": 40, \"fpsCap\": -5}", &warn);
  CHECK(c2.renderScale == 100);
  CHECK(c2.minScale == 50);
  CHECK(c2.fpsCap == 0);
  CHECK(!warn.empty());

  // Boolean fpsCap convenience (false -> 0, true -> 60).
  const BoostConfig c3 = parseBoostConfigJson("{\"fpsCap\": false}", &warn);
  CHECK(c3.fpsCap == 0);
  CHECK(warn.empty());
  const BoostConfig c4 = parseBoostConfigJson("{\"fpsCap\": true}", &warn);
  CHECK(c4.fpsCap == 60);
  CHECK(warn.empty());

  // Wrong types warn and keep defaults for that field.
  const BoostConfig c5 = parseBoostConfigJson("{\"renderScale\": \"75\", \"adaptive\": 123, \"adpf\": false}", &warn);
  CHECK(c5.renderScale == 100);
  CHECK(c5.adaptive == true);
  CHECK(c5.adpf == false);
  CHECK(!warn.empty());

  // Malformed JSON falls back cleanly to defaults.
  const BoostConfig bad1 = parseBoostConfigJson("{broken", &warn);
  CHECK(bad1.renderScale == 100 && bad1.minScale == 55 && bad1.fpsCap == 60);
  CHECK(!warn.empty());
  const BoostConfig bad2 = parseBoostConfigJson("[]", &warn);
  CHECK(bad2.renderScale == 100);
  CHECK(!warn.empty());
  const BoostConfig bad3 = parseBoostConfigJson("", &warn);
  CHECK(bad3.renderScale == 100);
  CHECK(!warn.empty());
}

void testConfigPathResolution() {
  CHECK(resolveBoostConfigPath("").empty());
  CHECK(resolveBoostConfigPath("/storage/emulated/0/Wyvern") ==
        std::filesystem::path("/storage/emulated/0/Wyvern/data/boost.json"));
  CHECK(resolveBoostConfigPath("/storage/emulated/0/Wyvern/") ==
        std::filesystem::path("/storage/emulated/0/Wyvern/data/boost.json"));
  CHECK(resolveBoostConfigPath("/storage/emulated/0/Wyvern/data") ==
        std::filesystem::path("/storage/emulated/0/Wyvern/data/boost.json"));
  CHECK(resolveBoostConfigPath("/storage/emulated/0/Wyvern/data/") ==
        std::filesystem::path("/storage/emulated/0/Wyvern/data/boost.json"));
  CHECK(resolveBoostConfigPath("/storage/emulated/0/Wyvern/data/boost.json") ==
        std::filesystem::path("/storage/emulated/0/Wyvern/data/boost.json"));
}

void testQualityLadderStepDownAndFloor() {
  QualityLadderParams p{};
  p.baseScale = 75;
  p.minScale = 55;
  p.adaptive = true;
  QualityLadder ladder(p);

  CHECK(ladder.currentScale() == 75);

  // Neutral / hysteresis band does not step.
  auto d = ladder.update(0.85f, 0.0);
  CHECK(!d.changed && ladder.currentScale() == 75);

  // Headroom > 0.85 steps down 5% per 2s poll down to minScale (55%).
  d = ladder.update(0.86f, 2.0);
  CHECK(d.changed && d.direction == LadderDirection::StepDown && d.oldScale == 75 && d.newScale == 70);

  // Immediate poll inside cooldown (< 2s) does not double-step.
  d = ladder.update(0.95f, 2.5);
  CHECK(!d.changed && ladder.currentScale() == 70);

  d = ladder.update(0.90f, 4.0);
  CHECK(d.changed && d.oldScale == 70 && d.newScale == 65);
  d = ladder.update(0.92f, 6.0);
  CHECK(d.changed && d.oldScale == 65 && d.newScale == 60);
  d = ladder.update(0.95f, 8.0);
  CHECK(d.changed && d.oldScale == 60 && d.newScale == 55);

  // At minScale (55%), stays clamped.
  d = ladder.update(0.99f, 10.0);
  CHECK(!d.changed && ladder.currentScale() == 55);
}

void testQualityLadderStepUpAndHysteresis() {
  QualityLadderParams p{};
  p.baseScale = 75;
  p.minScale = 55;
  p.adaptive = true;
  QualityLadder ladder(p);

  // Drive down to 65%.
  ladder.update(0.90f, 0.0);  // -> 70
  ladder.update(0.90f, 2.0);  // -> 65
  CHECK(ladder.currentScale() == 65);

  // Start cool window at t=10 (< 0.60).
  auto d = ladder.update(0.55f, 10.0);
  CHECK(!d.changed && ladder.currentScale() == 65);

  // Still under 30s at t=38 -> no step up yet.
  d = ladder.update(0.50f, 38.0);
  CHECK(!d.changed && ladder.currentScale() == 65);

  // Brief excursion to 0.62 at t=39 resets the 30s sustain timer!
  d = ladder.update(0.62f, 39.0);
  CHECK(!d.changed && ladder.currentScale() == 65);

  // Restart cool window at t=40.
  d = ladder.update(0.50f, 40.0);
  CHECK(!d.changed && ladder.currentScale() == 65);
  d = ladder.update(0.50f, 68.0);
  CHECK(!d.changed && ladder.currentScale() == 65);

  // Reaches 30s sustained below 0.60 at t=70 -> steps up 65 -> 70.
  d = ladder.update(0.55f, 70.0);
  CHECK(d.changed && d.direction == LadderDirection::StepUp && d.oldScale == 65 && d.newScale == 70);

  // Next step-up requires ANOTHER 30s (t=100).
  d = ladder.update(0.45f, 98.0);
  CHECK(!d.changed && ladder.currentScale() == 70);
  d = ladder.update(0.45f, 100.0);
  CHECK(d.changed && d.direction == LadderDirection::StepUp && d.oldScale == 70 && d.newScale == 75);

  // Never exceeds baseScale (75).
  d = ladder.update(0.10f, 140.0);
  CHECK(!d.changed && ladder.currentScale() == 75);
}

void testQualityLadderEdgeCases() {
  QualityLadderParams p{};
  p.baseScale = 75;
  p.minScale = 55;
  p.adaptive = true;
  QualityLadder ladder(p);

  // NaN and negative headroom ignored cleanly.
  auto d = ladder.update(std::numeric_limits<float>::quiet_NaN(), 2.0);
  CHECK(!d.changed && ladder.currentScale() == 75);
  d = ladder.update(-1.0f, 4.0);
  CHECK(!d.changed && ladder.currentScale() == 75);

  // Non-adaptive mode stays locked at baseScale.
  p.adaptive = false;
  QualityLadder locked(p);
  d = locked.update(0.99f, 2.0);
  CHECK(!d.changed && locked.currentScale() == 75);
}

void testRenderScaleMath() {
  // Floor device Infinix X670: 2400x1080 (landscape).
  auto r75 = computeScaledDimensions(2400, 1080, 75);
  CHECK(r75.valid && r75.width == 1800 && r75.height == 810);

  auto r65 = computeScaledDimensions(2400, 1080, 65);
  CHECK(r65.valid && r65.width == 1560 && r65.height == 702);

  auto r55 = computeScaledDimensions(2400, 1080, 55);
  CHECK(r55.valid && r55.width == 1320 && r55.height == 594);

  auto r50 = computeScaledDimensions(2400, 1080, 50);
  CHECK(r50.valid && r50.width == 1200 && r50.height == 540);

  auto r100 = computeScaledDimensions(2400, 1080, 100);
  CHECK(r100.valid && r100.width == 2400 && r100.height == 1080);

  // Short-side 64px floor preserved.
  auto tiny = computeScaledDimensions(100, 80, 50);
  CHECK(tiny.valid && tiny.height == 64 && tiny.width >= 64 && tiny.width <= 100);

  // Bounds checks reject invalid sizes.
  CHECK(!computeScaledDimensions(0, 1080, 75).valid);
  CHECK(!computeScaledDimensions(-100, 1080, 75).valid);
  CHECK(!computeScaledDimensions(32, 32, 75).valid);
  CHECK(!computeScaledDimensions(20000, 1080, 75).valid);

  // Viewport adjustment: native fullscreen -> scaled.
  float vpFull[4] = {0.0f, 0.0f, 2400.0f, 1080.0f};
  CHECK(adjustViewportRect(vpFull, 2400, 1080, 1800, 810));
  CHECK(vpFull[0] == 0.0f && vpFull[1] == 0.0f && vpFull[2] == 1800.0f && vpFull[3] == 810.0f);

  // Already-scaled viewport -> NOT double-scaled!
  CHECK(!adjustViewportRect(vpFull, 2400, 1080, 1800, 810));
  CHECK(vpFull[2] == 1800.0f && vpFull[3] == 810.0f);

  // Sub-viewport positioned in right half of native screen -> proportionally scaled.
  float vpSub[4] = {1200.0f, 0.0f, 1200.0f, 1080.0f};
  CHECK(adjustViewportRect(vpSub, 2400, 1080, 1800, 810));
  CHECK(std::fabs(vpSub[0] - 900.0f) < 0.01f && std::fabs(vpSub[2] - 900.0f) < 0.01f &&
        std::fabs(vpSub[3] - 810.0f) < 0.01f);

  // Small offscreen target (e.g. 512x512 shadow/preview) -> untouched.
  float vpSmall[4] = {0.0f, 0.0f, 512.0f, 512.0f};
  CHECK(!adjustViewportRect(vpSmall, 2400, 1080, 1800, 810));
  CHECK(vpSmall[2] == 512.0f && vpSmall[3] == 512.0f);

  // NaN / invalid rect -> ignored cleanly.
  float vpNan[4] = {0.0f, 0.0f, std::numeric_limits<float>::quiet_NaN(), 1080.0f};
  CHECK(!adjustViewportRect(vpNan, 2400, 1080, 1800, 810));
}

void testUpscalerInterface() {
  BilinearUpscaler u;
  CHECK(u.mode() == UpscaleMode::Bilinear);
  CHECK(!u.requiresOffscreenTarget());
  CHECK(u.init());
  UpscaleFrameDesc d{};
  CHECK(d.sharpness == 0.0f && d.edgeSharpness == 1.0f);
  CHECK(!sharpeningRequiresPass(0));
  CHECK(sharpeningRequiresPass(1) && sharpeningRequiresPass(100));
  CHECK(std::fabs(sharpeningToStrength(0) - 0.0f) < 1e-6f);
  CHECK(std::fabs(sharpeningToStrength(50) - 0.5f) < 1e-6f);
  CHECK(std::fabs(sharpeningToStrength(100) - 1.0f) < 1e-6f);
  CHECK(std::fabs(sharpeningToEdgeSharpness(0) - 1.0f) < 1e-6f);
  CHECK(std::fabs(sharpeningToEdgeSharpness(50) - 2.0f) < 1e-6f);
  CHECK(std::fabs(sharpeningToEdgeSharpness(100) - 3.0f) < 1e-6f);
  d.inputWidth = 1800;
  d.inputHeight = 810;
  d.outputWidth = 2400;
  d.outputHeight = 1080;
  CHECK(u.dispatch(d));
  u.shutdown();
}

}  // namespace

int main() {
  testConfigDefaultsAndValid();
  testConfigClampingAndErrors();
  testConfigPathResolution();
  testQualityLadderStepDownAndFloor();
  testQualityLadderStepUpAndHysteresis();
  testQualityLadderEdgeCases();
  testRenderScaleMath();
  testUpscalerInterface();

  if (gFailures != 0) {
    std::fprintf(stderr, "\nwyvern_boost_tests FAILED (%d failure(s))\n", gFailures);
    return EXIT_FAILURE;
  }
  std::printf("wyvern_boost_tests: ALL 8 TEST SUITES PASSED.\n");
  return EXIT_SUCCESS;
}

// Copyright 2026 The open-dlight Authors
// SPDX-License-Identifier: Apache-2.0

#include "modules/lighting_engine/lighting_engine.h"

#include "modules/test_support/unit_test.h"

namespace open_dlight::lighting {
namespace {

TEST(LightingEngineTest, OffSafeStagingDoesNotForceLampOn) {
  LightingEngine engine;
  EXPECT_FALSE(engine.state().on);

  // Updating brightness and color temperature while off MUST leave `on == false`.
  StatePatch patch{};
  patch.has_brightness = true;
  patch.brightness_pct = 35;
  patch.has_kelvin = true;
  patch.color_temp_kelvin = 3000;
  const auto updated = engine.ApplyPatch(patch);

  EXPECT_FALSE(updated.on);
  EXPECT_EQ(updated.brightness_pct, static_cast<uint8_t>(35));
  EXPECT_EQ(updated.color_temp_kelvin, static_cast<uint16_t>(3000));
  EXPECT_EQ(updated.warm_pwm_permille, static_cast<uint16_t>(0));
  EXPECT_EQ(updated.cool_pwm_permille, static_cast<uint16_t>(0));
}

TEST(LightingEngineTest, TurningOnComputesWarmAndCoolPwmChannels) {
  LightingEngine engine;
  StatePatch patch{};
  patch.has_on = true;
  patch.on = true;
  patch.has_brightness = true;
  patch.brightness_pct = 100;
  patch.has_kelvin = true;
  patch.color_temp_kelvin = 2600;  // Full warm
  auto st = engine.ApplyPatch(patch);

  EXPECT_TRUE(st.on);
  EXPECT_EQ(st.slider_0_100, static_cast<uint8_t>(100));
  EXPECT_TRUE(st.warm_pwm_permille > 900);
  EXPECT_EQ(st.cool_pwm_permille, static_cast<uint16_t>(0));

  // Switch to full cool (6000K -> slider=0) and clamp out-of-range inputs cleanly
  StatePatch cool_patch{};
  cool_patch.has_brightness = true;
  cool_patch.brightness_pct = 150;  // Clamped to 100
  cool_patch.has_kelvin = true;
  cool_patch.color_temp_kelvin = 9000;  // Clamped to 6000
  st = engine.ApplyPatch(cool_patch);

  EXPECT_EQ(st.brightness_pct, static_cast<uint8_t>(100));
  EXPECT_EQ(st.color_temp_kelvin, static_cast<uint16_t>(6000));
  EXPECT_EQ(st.slider_0_100, static_cast<uint8_t>(0));
  EXPECT_EQ(st.warm_pwm_permille, static_cast<uint16_t>(0));
  EXPECT_TRUE(st.cool_pwm_permille > 900);
}

TEST(LightingEngineTest, SyncFromMegawinSliderUpdatesKelvinAndState) {
  LightingEngine engine;
  const auto st = engine.ApplyMegawinTelemetry(/*on=*/true, /*slider_0_100=*/50,
                                               /*brightness_pct=*/60);
  EXPECT_TRUE(st.on);
  EXPECT_EQ(st.brightness_pct, static_cast<uint8_t>(60));
  EXPECT_EQ(st.color_temp_kelvin, static_cast<uint16_t>(4300));
  EXPECT_TRUE(st.warm_pwm_permille > 0);
  EXPECT_TRUE(st.cool_pwm_permille > 0);
}

}  // namespace
}  // namespace open_dlight::lighting

#ifdef OPEN_DLIGHT_STANDALONE_TEST
int main() {
  for (const auto& tc : ::open_dlight::test_detail::Registry()) {
    tc.fn();
  }
  if (::open_dlight::test_detail::Failures() > 0) {
    std::fprintf(stderr, "FAILED: %d assertion(s)\n",
                 ::open_dlight::test_detail::Failures());
    return 1;
  }
  std::printf("PASSED %zu C++20 LightingEngine tests\n",
              ::open_dlight::test_detail::Registry().size());
  return 0;
}
#endif

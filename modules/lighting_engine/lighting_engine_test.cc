// Copyright 2026 The open-dlight Authors
// SPDX-License-Identifier: Apache-2.0

#include "modules/lighting_engine/lighting_engine.h"

#include "modules/test_support/unit_test.h"

namespace open_dlight::lighting {
namespace {

TEST(LightingEngineTest, OffSafeStagingDoesNotForceLampOn) {
  ComputedState default_state{};
  EXPECT_EQ(default_state.slider_0_100, LightingEngine::KelvinToSlider(4000));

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

TEST(LightingEngineTest, ThermalEnvelopeAndTemporalWaveformsRestoreBaseline) {
  LightingEngine engine;
  for (uint16_t bri = 0; bri <= 100; bri += 10) {
    for (uint16_t k = 2600; k <= 6000; k += 200) {
      StatePatch p{};
      p.has_on = true;
      p.on = true;
      p.has_brightness = true;
      p.brightness_pct = static_cast<uint8_t>(bri);
      p.has_kelvin = true;
      p.color_temp_kelvin = k;
      const auto s = engine.ApplyPatch(p);
      EXPECT_TRUE(static_cast<uint32_t>(s.warm_pwm_permille) +
                      static_cast<uint32_t>(s.cool_pwm_permille) <=
                  kMaxCombinedPermille);
      EXPECT_TRUE(s.ledc_warm_10bit <= kMaxLedc10Bit);
      EXPECT_TRUE(s.ledc_cool_10bit <= kMaxLedc10Bit);
    }
  }

  // Set baseline 3000K @ 35% ON, run 2-cycle 6000K DoublePulse, verify restore.
  StatePatch base{};
  base.has_on = true;
  base.on = true;
  base.has_brightness = true;
  base.brightness_pct = 35;
  base.has_kelvin = true;
  base.color_temp_kelvin = 3000;
  (void)engine.ApplyPatch(base);

  const auto wf0 =
      engine.StartWaveform(WaveformKind::kDoublePulse, 6000, 95, 1000, 2);
  EXPECT_EQ(wf0.active_waveform, WaveformKind::kDoublePulse);
  const auto peak = engine.Tick(100);
  EXPECT_TRUE(peak.ledc_cool_10bit > 400);
  const auto done = engine.Tick(1950);
  EXPECT_EQ(done.active_waveform, WaveformKind::kNone);
  EXPECT_EQ(done.color_temp_kelvin, static_cast<uint16_t>(3000));
  EXPECT_EQ(done.brightness_pct, static_cast<uint8_t>(35));

  // Verify Breathe, Candle, PomodoroWarmdown, and Sunrise waveforms.
  (void)engine.StartWaveform(WaveformKind::kBreathe, 2700, 80, 1000, 0);
  EXPECT_TRUE(engine.Tick(250).warm_pwm_permille > 0);
  (void)engine.StartWaveform(WaveformKind::kCandle, 2600, 50, 800, 0);
  EXPECT_TRUE(engine.Tick(100).warm_pwm_permille > 0);
  (void)engine.StartWaveform(WaveformKind::kPomodoroWarmdown, 2800, 70, 2000, 1);
  EXPECT_TRUE(engine.Tick(1000).color_temp_kelvin < 5600);
  const auto warm_done = engine.Tick(1000);
  EXPECT_EQ(warm_done.active_waveform, WaveformKind::kNone);
  EXPECT_TRUE(warm_done.on);
  EXPECT_EQ(warm_done.color_temp_kelvin, static_cast<uint16_t>(2800));
  EXPECT_EQ(warm_done.brightness_pct, static_cast<uint8_t>(70));
  (void)engine.StartWaveform(WaveformKind::kSunrise, 5200, 90, 1000, 1);
  const auto sun_done = engine.Tick(1000);
  EXPECT_EQ(sun_done.active_waveform, WaveformKind::kNone);
  EXPECT_TRUE(sun_done.on);
  EXPECT_EQ(sun_done.color_temp_kelvin, static_cast<uint16_t>(5200));
  EXPECT_EQ(sun_done.brightness_pct, static_cast<uint8_t>(90));

  uint16_t w = 900;
  uint16_t c = 900;
  LightingEngine::ClampThermalEnvelope(w, c);
  EXPECT_TRUE(static_cast<uint32_t>(w) + static_cast<uint32_t>(c) <=
              kMaxCombinedPermille);
  EXPECT_EQ(LightingEngine::PermilleToLedc10Bit(1), static_cast<uint16_t>(1));
  EXPECT_EQ(LightingEngine::PermilleToLedc10Bit(1050), kMaxLedc10Bit);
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

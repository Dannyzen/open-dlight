// Copyright 2026 The open-dlight Authors
// SPDX-License-Identifier: Apache-2.0

#include "modules/lighting_engine/lighting_engine.h"

#include <algorithm>

namespace open_dlight::lighting {

LightingEngine::LightingEngine() noexcept { RecomputePwm(); }

uint8_t LightingEngine::KelvinToSlider(uint16_t kelvin) noexcept {
  // Hardware verified via 0x0714 LUTs (tid=0..34): slider=0 is 6000K Cool,
  // slider=100 is 2600K Warm.
  const uint16_t clamped = std::clamp(kelvin, kMinKelvin, kMaxKelvin);
  const uint32_t num =
      static_cast<uint32_t>(kMaxKelvin - clamped) * 100U + 1700U;
  return static_cast<uint8_t>(num / (kMaxKelvin - kMinKelvin));
}

uint16_t LightingEngine::SliderToKelvin(uint8_t slider_0_100) noexcept {
  const uint8_t clamped =
      std::min<uint8_t>(slider_0_100, static_cast<uint8_t>(100));
  const uint32_t drop =
      (static_cast<uint32_t>(clamped) * (kMaxKelvin - kMinKelvin) + 50U) / 100U;
  return static_cast<uint16_t>(kMaxKelvin - drop);
}

const ComputedState& LightingEngine::ApplyPatch(
    const StatePatch& patch) noexcept {
  if (patch.has_on) {
    state_.on = patch.on;
  }
  if (patch.has_brightness) {
    state_.brightness_pct =
        std::min<uint8_t>(patch.brightness_pct, static_cast<uint8_t>(100));
  }
  if (patch.has_kelvin) {
    state_.color_temp_kelvin =
        std::clamp(patch.color_temp_kelvin, kMinKelvin, kMaxKelvin);
    state_.slider_0_100 = KelvinToSlider(state_.color_temp_kelvin);
  }
  RecomputePwm();
  return state_;
}

const ComputedState& LightingEngine::ApplyMegawinTelemetry(
    bool on, uint8_t slider_0_100, uint8_t brightness_pct) noexcept {
  state_.on = on;
  state_.slider_0_100 =
      std::min<uint8_t>(slider_0_100, static_cast<uint8_t>(100));
  state_.color_temp_kelvin = SliderToKelvin(state_.slider_0_100);
  state_.brightness_pct =
      std::min<uint8_t>(brightness_pct, static_cast<uint8_t>(100));
  RecomputePwm();
  return state_;
}

void LightingEngine::RecomputePwm() noexcept {
  if (!state_.on || state_.brightness_pct == 0U) {
    state_.warm_pwm_permille = 0U;
    state_.cool_pwm_permille = 0U;
    return;
  }
  // Quadratic perceptual gamma curve (0..1000 permille) split across
  // Cool (slider=0 -> 6000K) and Warm (slider=100 -> 2600K) channels.
  const uint32_t bri = state_.brightness_pct;
  const uint32_t total_permille = (bri * bri * 1000U + 5000U) / 10000U;
  const uint32_t warm_ratio = state_.slider_0_100;
  const uint32_t cool_ratio = 100U - warm_ratio;

  state_.warm_pwm_permille =
      static_cast<uint16_t>((total_permille * warm_ratio + 50U) / 100U);
  state_.cool_pwm_permille =
      static_cast<uint16_t>((total_permille * cool_ratio + 50U) / 100U);
}

}  // namespace open_dlight::lighting

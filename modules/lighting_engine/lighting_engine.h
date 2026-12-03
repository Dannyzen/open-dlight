// Copyright 2026 The open-dlight Authors
// SPDX-License-Identifier: Apache-2.0
//
// Deterministic off-safe lighting state machine & perceptual PWM mixer.

#pragma once

#include <cstdint>

namespace open_dlight::lighting {

inline constexpr uint16_t kMinKelvin = 2600;
inline constexpr uint16_t kMaxKelvin = 6000;

struct ComputedState {
  bool on = false;
  uint8_t brightness_pct = 50;
  uint16_t color_temp_kelvin = 4000;
  uint8_t slider_0_100 = 41;
  uint16_t warm_pwm_permille = 0;
  uint16_t cool_pwm_permille = 0;
};

struct StatePatch {
  bool has_on = false;
  bool on = false;
  bool has_brightness = false;
  uint8_t brightness_pct = 0;
  bool has_kelvin = false;
  uint16_t color_temp_kelvin = 0;
};

class LightingEngine {
 public:
  LightingEngine() noexcept;

  [[nodiscard]] const ComputedState& state() const noexcept { return state_; }

  const ComputedState& ApplyPatch(const StatePatch& patch) noexcept;

  const ComputedState& ApplyMegawinTelemetry(bool on,
                                             uint8_t slider_0_100,
                                             uint8_t brightness_pct) noexcept;

  [[nodiscard]] static uint8_t KelvinToSlider(uint16_t kelvin) noexcept;
  [[nodiscard]] static uint16_t SliderToKelvin(uint8_t slider_0_100) noexcept;

 private:
  void RecomputePwm() noexcept;

  ComputedState state_{};
};

}  // namespace open_dlight::lighting

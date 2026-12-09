// Copyright 2026 The open-dlight Authors
// SPDX-License-Identifier: Apache-2.0
//
// Deterministic off-safe lighting state machine, 14W thermal guard, and
// integer-only temporal waveform synthesizer for GED7 (GPIO 32/33 20 kHz LEDC).

#pragma once

#include <cstdint>

namespace open_dlight::lighting {

inline constexpr uint16_t kMinKelvin = 2600;
inline constexpr uint16_t kMaxKelvin = 6000;
inline constexpr uint16_t kMaxCombinedPermille = 1050;
inline constexpr uint16_t kMaxLedc10Bit = 1023;

enum class WaveformKind : uint8_t {
  kNone = 0,
  kBreathe = 1,
  kDoublePulse = 2,
  kCandle = 3,
  kPomodoroWarmdown = 4,
  kSunrise = 5,
};

struct ComputedState {
  bool on = false;
  uint8_t brightness_pct = 50;
  uint16_t color_temp_kelvin = 4000;
  uint8_t slider_0_100 = 59;
  uint16_t warm_pwm_permille = 0;
  uint16_t cool_pwm_permille = 0;
  uint16_t ledc_warm_10bit = 0;
  uint16_t ledc_cool_10bit = 0;
  WaveformKind active_waveform = WaveformKind::kNone;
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

  const ComputedState& StartWaveform(WaveformKind kind,
                                     uint16_t target_kelvin,
                                     uint8_t peak_brightness_pct,
                                     uint32_t period_ms,
                                     uint16_t cycles) noexcept;

  const ComputedState& Tick(uint32_t dt_ms) noexcept;

  [[nodiscard]] static uint8_t KelvinToSlider(uint16_t kelvin) noexcept;
  [[nodiscard]] static uint16_t SliderToKelvin(uint8_t slider_0_100) noexcept;
  [[nodiscard]] static uint16_t PermilleToLedc10Bit(uint16_t permille) noexcept;
  static void ClampThermalEnvelope(uint16_t& warm_permille,
                                   uint16_t& cool_permille) noexcept;

 private:
  struct ActiveWaveform {
    WaveformKind kind = WaveformKind::kNone;
    uint16_t target_kelvin = 4000;
    uint8_t peak_brightness_pct = 80;
    uint32_t period_ms = 1000;
    uint16_t cycles_limit = 0;
    uint64_t elapsed_ms = 0;
    uint32_t lfsr = 0xACE12026U;
  };

  void RecomputeSteadyPwm() noexcept;
  void EvaluateWaveform() noexcept;
  void SynthesizeOutput(bool on,
                        uint8_t brightness_pct,
                        uint16_t kelvin,
                        bool has_luma_override,
                        uint16_t luma_override_permille,
                        WaveformKind active_waveform) noexcept;

  bool steady_on_ = false;
  uint8_t steady_brightness_pct_ = 50;
  uint16_t steady_kelvin_ = 4000;
  ActiveWaveform waveform_{};
  ComputedState state_{};
};

}  // namespace open_dlight::lighting

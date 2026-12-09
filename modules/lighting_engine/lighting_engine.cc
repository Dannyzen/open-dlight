// Copyright 2026 The open-dlight Authors
// SPDX-License-Identifier: Apache-2.0

#include "modules/lighting_engine/lighting_engine.h"

#include <algorithm>
#include <cstdlib>

namespace open_dlight::lighting {
namespace {

constexpr uint32_t SmoothstepPermille(uint32_t t_0_1000) noexcept {
  const uint64_t t = t_0_1000 > 1000U ? 1000ULL : static_cast<uint64_t>(t_0_1000);
  const uint64_t t2 = (t * t) / 1000ULL;
  const uint64_t t3 = (t2 * t) / 1000ULL;
  const uint64_t num = 3ULL * t2;
  const uint64_t sub = 2ULL * t3;
  return static_cast<uint32_t>(num > sub ? (num - sub) : 0ULL);
}

}  // namespace

LightingEngine::LightingEngine() noexcept { RecomputeSteadyPwm(); }

uint8_t LightingEngine::KelvinToSlider(uint16_t kelvin) noexcept {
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

uint16_t LightingEngine::PermilleToLedc10Bit(uint16_t permille) noexcept {
  if (permille == 0U) {
    return 0U;
  }
  const uint32_t scaled = (static_cast<uint32_t>(permille) * 1024U) / 1000U;
  if (scaled == 0U) {
    return 1U;
  }
  return scaled > kMaxLedc10Bit ? kMaxLedc10Bit : static_cast<uint16_t>(scaled);
}

void LightingEngine::ClampThermalEnvelope(uint16_t& warm_permille,
                                          uint16_t& cool_permille) noexcept {
  const uint32_t sum =
      static_cast<uint32_t>(warm_permille) + static_cast<uint32_t>(cool_permille);
  if (sum > kMaxCombinedPermille) {
    warm_permille = static_cast<uint16_t>(
        (static_cast<uint32_t>(warm_permille) * kMaxCombinedPermille) / sum);
    cool_permille = static_cast<uint16_t>(
        (static_cast<uint32_t>(cool_permille) * kMaxCombinedPermille) / sum);
  }
}

const ComputedState& LightingEngine::ApplyPatch(
    const StatePatch& patch) noexcept {
  if (patch.has_on) {
    steady_on_ = patch.on;
  }
  if (patch.has_brightness) {
    steady_brightness_pct_ =
        std::min<uint8_t>(patch.brightness_pct, static_cast<uint8_t>(100));
  }
  if (patch.has_kelvin) {
    steady_kelvin_ = std::clamp(patch.color_temp_kelvin, kMinKelvin, kMaxKelvin);
  }
  waveform_.kind = WaveformKind::kNone;
  RecomputeSteadyPwm();
  return state_;
}

const ComputedState& LightingEngine::ApplyMegawinTelemetry(
    bool on, uint8_t slider_0_100, uint8_t brightness_pct) noexcept {
  steady_on_ = on;
  const uint8_t clamped_slider =
      std::min<uint8_t>(slider_0_100, static_cast<uint8_t>(100));
  steady_kelvin_ = SliderToKelvin(clamped_slider);
  steady_brightness_pct_ =
      std::min<uint8_t>(brightness_pct, static_cast<uint8_t>(100));
  waveform_.kind = WaveformKind::kNone;
  SynthesizeOutput(steady_on_,
                   steady_brightness_pct_,
                   steady_kelvin_,
                   /*has_luma_override=*/false,
                   /*luma_override_permille=*/0U,
                   WaveformKind::kNone);
  state_.slider_0_100 = clamped_slider;
  return state_;
}

const ComputedState& LightingEngine::StartWaveform(
    WaveformKind kind,
    uint16_t target_kelvin,
    uint8_t peak_brightness_pct,
    uint32_t period_ms,
    uint16_t cycles) noexcept {
  if (kind == WaveformKind::kNone) {
    waveform_.kind = WaveformKind::kNone;
    RecomputeSteadyPwm();
    return state_;
  }
  waveform_.kind = kind;
  waveform_.target_kelvin = std::clamp(target_kelvin, kMinKelvin, kMaxKelvin);
  waveform_.peak_brightness_pct =
      std::clamp<uint8_t>(peak_brightness_pct, 1U, 100U);
  waveform_.period_ms = std::max<uint32_t>(period_ms, 200U);
  waveform_.cycles_limit = cycles;
  waveform_.elapsed_ms = 0ULL;
  waveform_.lfsr = 0xACE12026U;
  EvaluateWaveform();
  return state_;
}

const ComputedState& LightingEngine::Tick(uint32_t dt_ms) noexcept {
  if (waveform_.kind == WaveformKind::kNone) {
    return state_;
  }
  waveform_.elapsed_ms += static_cast<uint64_t>(dt_ms);
  const uint32_t lsb = waveform_.lfsr & 1U;
  waveform_.lfsr >>= 1U;
  if (lsb != 0U) {
    waveform_.lfsr ^= 0xB4000001U;
  }

  if (waveform_.cycles_limit > 0U) {
    const uint64_t budget = static_cast<uint64_t>(waveform_.period_ms) *
                            static_cast<uint64_t>(waveform_.cycles_limit);
    if (waveform_.elapsed_ms >= budget) {
      const WaveformKind finished_kind = waveform_.kind;
      waveform_.kind = WaveformKind::kNone;
      if (finished_kind == WaveformKind::kSunrise ||
          finished_kind == WaveformKind::kPomodoroWarmdown) {
        steady_on_ = true;
        steady_brightness_pct_ = waveform_.peak_brightness_pct;
        steady_kelvin_ = waveform_.target_kelvin;
      }
      RecomputeSteadyPwm();
      return state_;
    }
  }
  EvaluateWaveform();
  return state_;
}

void LightingEngine::RecomputeSteadyPwm() noexcept {
  SynthesizeOutput(steady_on_,
                   steady_brightness_pct_,
                   steady_kelvin_,
                   /*has_luma_override=*/false,
                   /*luma_override_permille=*/0U,
                   WaveformKind::kNone);
}

void LightingEngine::EvaluateWaveform() noexcept {
  const uint32_t phase_ms =
      static_cast<uint32_t>(waveform_.elapsed_ms % waveform_.period_ms);
  const uint32_t phase_1000 = static_cast<uint32_t>(
      (static_cast<uint64_t>(phase_ms) * 1000ULL) / waveform_.period_ms);
  const uint32_t peak_b = waveform_.peak_brightness_pct;
  const uint32_t peak_permille =
      std::max<uint32_t>((peak_b * peak_b * 1000U + 5000U) / 10000U, 10U);

  uint8_t bri_pct = waveform_.peak_brightness_pct;
  uint16_t kelvin = waveform_.target_kelvin;
  uint16_t luma_permille = static_cast<uint16_t>(peak_permille);

  switch (waveform_.kind) {
    case WaveformKind::kNone:
      RecomputeSteadyPwm();
      return;
    case WaveformKind::kBreathe: {
      const uint32_t tri =
          phase_1000 < 500U ? (phase_1000 * 2U) : ((1000U - phase_1000) * 2U);
      const uint32_t eased = SmoothstepPermille(tri);
      const uint32_t floor = (peak_permille * 12U) / 100U;
      luma_permille = static_cast<uint16_t>(
          floor + ((peak_permille - floor) * eased) / 1000U);
      bri_pct = static_cast<uint8_t>(std::clamp<uint32_t>(
          (peak_b * (120U + (880U * eased) / 1000U)) / 1000U, 1U, 100U));
      break;
    }
    case WaveformKind::kDoublePulse: {
      uint32_t env = 0U;
      if (phase_1000 < 200U) {
        const uint32_t d =
            phase_1000 >= 100U ? (phase_1000 - 100U) : (100U - phase_1000);
        env = SmoothstepPermille(1000U - d * 10U);
      } else if (phase_1000 >= 320U && phase_1000 < 520U) {
        const uint32_t d =
            phase_1000 >= 420U ? (phase_1000 - 420U) : (420U - phase_1000);
        env = SmoothstepPermille(1000U - d * 10U);
      }
      const uint32_t valley = (peak_permille * 12U) / 100U;
      luma_permille = static_cast<uint16_t>(
          valley + ((peak_permille - valley) * env) / 1000U);
      bri_pct = static_cast<uint8_t>(std::clamp<uint32_t>(
          (peak_b * (150U + (850U * env) / 1000U)) / 1000U, 1U, 100U));
      break;
    }
    case WaveformKind::kCandle: {
      const uint32_t jitter = waveform_.lfsr & 0xFFU;
      const uint32_t scale_1000 = 650U + (jitter * 350U) / 255U;
      luma_permille = static_cast<uint16_t>(
          std::max<uint32_t>((peak_permille * scale_1000) / 1000U, 2U));
      const uint16_t k_shift =
          static_cast<uint16_t>(((waveform_.lfsr >> 8U) & 0xFFU) % 220U);
      kelvin = std::clamp<uint16_t>(
          static_cast<uint16_t>(waveform_.target_kelvin + k_shift),
          kMinKelvin,
          kMaxKelvin);
      break;
    }
    case WaveformKind::kPomodoroWarmdown: {
      constexpr uint32_t kStartK = 5600U;
      const uint32_t end_k = waveform_.target_kelvin;
      const uint32_t cur_k =
          kStartK >= end_k
              ? (kStartK - ((kStartK - end_k) * phase_1000) / 1000U)
              : (kStartK + ((end_k - kStartK) * phase_1000) / 1000U);
      kelvin = static_cast<uint16_t>(cur_k);
      break;
    }
    case WaveformKind::kSunrise: {
      const uint32_t eased = SmoothstepPermille(phase_1000);
      luma_permille = static_cast<uint16_t>(
          std::max<uint32_t>(1U + ((peak_permille - 1U) * eased) / 1000U, 1U));
      const uint32_t end_k = std::max<uint32_t>(waveform_.target_kelvin, kMinKelvin);
      kelvin = static_cast<uint16_t>(
          kMinKelvin + ((end_k - kMinKelvin) * eased) / 1000U);
      bri_pct = static_cast<uint8_t>(
          std::clamp<uint32_t>((peak_b * eased) / 1000U, 1U, 100U));
      break;
    }
  }

  SynthesizeOutput(/*on=*/true,
                   bri_pct,
                   kelvin,
                   /*has_luma_override=*/true,
                   luma_permille,
                   waveform_.kind);
}

void LightingEngine::SynthesizeOutput(bool on,
                                      uint8_t brightness_pct,
                                      uint16_t kelvin,
                                      bool has_luma_override,
                                      uint16_t luma_override_permille,
                                      WaveformKind active_waveform) noexcept {
  const uint8_t bri =
      std::min<uint8_t>(brightness_pct, static_cast<uint8_t>(100));
  const uint16_t clamped_k = std::clamp(kelvin, kMinKelvin, kMaxKelvin);
  const uint8_t slider = KelvinToSlider(clamped_k);

  state_.on = on;
  state_.brightness_pct = bri;
  state_.color_temp_kelvin = clamped_k;
  state_.slider_0_100 = slider;
  state_.active_waveform = active_waveform;

  if (!on || (bri == 0U && (!has_luma_override || luma_override_permille == 0U))) {
    state_.warm_pwm_permille = 0U;
    state_.cool_pwm_permille = 0U;
    state_.ledc_warm_10bit = 0U;
    state_.ledc_cool_10bit = 0U;
    return;
  }

  uint32_t base_permille = 0U;
  if (has_luma_override) {
    base_permille = std::min<uint32_t>(luma_override_permille, 1000U);
  } else {
    const uint32_t quad =
        (static_cast<uint32_t>(bri) * static_cast<uint32_t>(bri) * 1000U + 5000U) /
        10000U;
    base_permille = (bri > 0U && quad == 0U) ? 1U : quad;
  }

  const uint32_t warm_ratio = slider;
  const uint32_t cool_ratio = 100U - warm_ratio;
  const uint32_t mid_balance = std::min(warm_ratio, cool_ratio);
  const uint32_t boosted_total = (base_permille * (1000U + mid_balance)) / 1000U;

  uint16_t warm =
      static_cast<uint16_t>((boosted_total * warm_ratio + 50U) / 100U);
  uint16_t cool =
      static_cast<uint16_t>((boosted_total * cool_ratio + 50U) / 100U);
  ClampThermalEnvelope(warm, cool);

  state_.warm_pwm_permille = warm;
  state_.cool_pwm_permille = cool;
  state_.ledc_warm_10bit = PermilleToLedc10Bit(warm);
  state_.ledc_cool_10bit = PermilleToLedc10Bit(cool);
}

}  // namespace open_dlight::lighting

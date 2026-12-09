// Copyright 2026 The open-dlight Authors
// SPDX-License-Identifier: Apache-2.0
//
// C/C++ FFI header for `dlight_pw_kernel_core` (`#![no_std]` Rust crate).

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum DLightRustWaveformKind {
  DLIGHT_WAVEFORM_NONE = 0,
  DLIGHT_WAVEFORM_BREATHE = 1,
  DLIGHT_WAVEFORM_DOUBLE_PULSE = 2,
  DLIGHT_WAVEFORM_CANDLE = 3,
  DLIGHT_WAVEFORM_POMODORO_WARMDOWN = 4,
  DLIGHT_WAVEFORM_SUNRISE = 5,
} DLightRustWaveformKind;

typedef struct DLightHardwarePwmFrame {
  bool on;
  uint8_t brightness_pct;
  uint16_t color_temp_kelvin;
  uint8_t slider_0_100;
  uint16_t warm_permille;
  uint16_t cool_permille;
  uint16_t ledc_warm_10bit;
  uint16_t ledc_cool_10bit;
  uint8_t active_waveform;
} DLightHardwarePwmFrame;

// Compile-time verified 64-byte, 8-byte-aligned opaque storage so C/C++ callers
// can safely allocate `DLightKernelLightEngineOpaque` on the stack or in `.bss`.
typedef struct DLightKernelLightEngineOpaque {
  uint64_t _opaque[8];
} DLightKernelLightEngineOpaque;

size_t dlight_rust_engine_size(void);
size_t dlight_rust_engine_align(void);

bool dlight_rust_engine_init(DLightKernelLightEngineOpaque* out_engine);

bool dlight_rust_engine_set_steady(DLightKernelLightEngineOpaque* engine,
                                   bool has_on,
                                   bool on,
                                   bool has_brightness,
                                   uint8_t brightness_pct,
                                   bool has_kelvin,
                                   uint16_t kelvin,
                                   DLightHardwarePwmFrame* out_frame);

bool dlight_rust_engine_start_waveform(DLightKernelLightEngineOpaque* engine,
                                       uint8_t waveform_kind,
                                       uint16_t target_kelvin,
                                       uint8_t peak_brightness_pct,
                                       uint32_t period_ms,
                                       uint16_t cycles,
                                       DLightHardwarePwmFrame* out_frame);

bool dlight_rust_engine_tick(DLightKernelLightEngineOpaque* engine,
                             uint32_t dt_ms,
                             DLightHardwarePwmFrame* out_frame);

#ifdef __cplusplus
}  // extern "C"
#endif

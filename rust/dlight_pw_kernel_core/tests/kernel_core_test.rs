// Copyright 2026 The open-dlight Authors
// SPDX-License-Identifier: Apache-2.0

use core::ptr;
use dlight_pw_kernel_core::engine::{
    HardwarePwmFrame, KernelLightEngine, MAX_COMBINED_PERMILLE, MAX_LEDC_10BIT, MIN_KELVIN,
    WaveformKind,
};
use dlight_pw_kernel_core::ffi::{
    OPAQUE_STORAGE_ALIGN, OPAQUE_STORAGE_BYTES, dlight_rust_engine_align, dlight_rust_engine_init,
    dlight_rust_engine_set_steady, dlight_rust_engine_size, dlight_rust_engine_start_waveform,
    dlight_rust_engine_tick,
};
use dlight_pw_kernel_core::scheduler::{KernelScheduler, Priority};

#[test]
fn off_safe_staging_and_14w_thermal_cap_never_exceed_1050_permille() {
    let mut eng = KernelLightEngine::new();

    // Off-safe staging: setting brightness & Kelvin while OFF keeps LEDC outputs at 0.
    let staged = eng.set_steady_state(None, Some(80), Some(2800));
    assert!(!staged.on);
    assert_eq!(staged.brightness_pct, 80);
    assert_eq!(staged.color_temp_kelvin, 2800);
    assert_eq!(staged.warm_permille, 0);
    assert_eq!(staged.cool_permille, 0);
    assert_eq!(staged.ledc_warm_10bit, 0);
    assert_eq!(staged.ledc_cool_10bit, 0);

    // Exhaustively sweep brightness (0..=120) and Kelvin (2400..=6400) when ON:
    for bri in (0..=120u8).step_by(5) {
        for kelvin in (2400..=6400u16).step_by(100) {
            let f = eng.set_steady_state(Some(true), Some(bri), Some(kelvin));
            assert!(
                f.warm_permille + f.cool_permille <= MAX_COMBINED_PERMILLE,
                "14W thermal cap violated at bri={bri}, K={kelvin}: warm={} cool={}",
                f.warm_permille,
                f.cool_permille
            );
            assert!(f.ledc_warm_10bit <= MAX_LEDC_10BIT);
            assert!(f.ledc_cool_10bit <= MAX_LEDC_10BIT);
        }
    }

    // 1% nightlight produces non-zero 10-bit LEDC duty (true sub-percent candlelight).
    let nightlight = eng.set_steady_state(Some(true), Some(1), Some(2600));
    assert_eq!(nightlight.ledc_warm_10bit, 1);
    assert_eq!(nightlight.ledc_cool_10bit, 0);

    // Full warm (2600K) drives GPIO 33 warm channel; full cool (6000K) drives GPIO 32 cool channel.
    let warm = eng.set_steady_state(Some(true), Some(100), Some(2600));
    assert!(warm.warm_permille >= 1000);
    assert_eq!(warm.cool_permille, 0);
    assert_eq!(warm.slider_0_100, 100);

    let cool = eng.set_steady_state(Some(true), Some(100), Some(6000));
    assert_eq!(cool.warm_permille, 0);
    assert!(cool.cool_permille >= 1000);
    assert_eq!(cool.slider_0_100, 0);
}

#[test]
fn finite_double_pulse_alert_modulates_and_restores_previous_steady_state() {
    let mut eng = KernelLightEngine::new();
    let baseline = eng.set_steady_state(Some(true), Some(40), Some(3200));
    assert_eq!(baseline.active_waveform, WaveformKind::None);

    // Agent finishes build: trigger 2-cycle crisp 6000K DoublePulse (1000ms period).
    let f0 = eng.start_waveform(WaveformKind::DoublePulse, 6000, 95, 1000, 2);
    assert_eq!(f0.active_waveform, WaveformKind::DoublePulse);
    assert_eq!(f0.color_temp_kelvin, 6000);

    let peak = eng.tick(100);
    assert!(peak.cool_permille > 500);
    assert_eq!(peak.warm_permille, 0);

    let valley = eng.tick(150);
    assert!(valley.cool_permille < peak.cool_permille);

    // Advancing past 2 full periods (2000ms total) automatically restores baseline 3200K @ 40%!
    let restored = eng.tick(1800);
    assert_eq!(restored.active_waveform, WaveformKind::None);
    assert!(restored.on);
    assert_eq!(restored.brightness_pct, 40);
    assert_eq!(restored.color_temp_kelvin, 3200);
}

#[test]
fn continuous_breathe_candle_sunrise_and_pomodoro_shift_channels_smoothly() {
    let mut eng = KernelLightEngine::new();
    let _ = eng.start_waveform(WaveformKind::Breathe, 2700, 80, 2000, 0);
    let mut min_warm = u16::MAX;
    let mut max_warm = 0u16;
    for _ in 0..40 {
        let f = eng.tick(50);
        assert!(f.warm_permille + f.cool_permille <= MAX_COMBINED_PERMILLE);
        min_warm = min_warm.min(f.warm_permille);
        max_warm = max_warm.max(f.warm_permille);
    }
    assert!(max_warm > min_warm + 300);

    // Candle shimmer stays strictly within thermal limits and warm Kelvin band.
    let _ = eng.start_waveform(WaveformKind::Candle, 2600, 45, 800, 0);
    for _ in 0..16 {
        let c = eng.tick(50);
        assert!(c.color_temp_kelvin >= MIN_KELVIN && c.color_temp_kelvin <= 2900);
        assert!(c.warm_permille + c.cool_permille <= MAX_COMBINED_PERMILLE);
    }

    // Pomodoro warm-down shifts from 5600K crisp focus toward 2700K warm rest across 1 cycle
    // and lands steadily on the warm target upon completion.
    let p_start = eng.start_waveform(WaveformKind::PomodoroWarmdown, 2700, 75, 10_000, 1);
    assert!(p_start.color_temp_kelvin >= 5200);
    let p_mid = eng.tick(5_000);
    assert!(p_mid.color_temp_kelvin < p_start.color_temp_kelvin);
    assert!(p_mid.color_temp_kelvin > 3000);
    let p_done = eng.tick(5_000);
    assert_eq!(p_done.active_waveform, WaveformKind::None);
    assert!(p_done.on);
    assert_eq!(p_done.color_temp_kelvin, 2700);
    assert_eq!(p_done.brightness_pct, 75);

    // Sunrise ramps from OFF/amber to steady ON morning daylight (5200K @ 85%).
    let _ = eng.set_steady_state(Some(false), Some(10), Some(2600));
    let s0 = eng.start_waveform(WaveformKind::Sunrise, 5200, 85, 4_000, 1);
    assert_eq!(s0.color_temp_kelvin, 2600);
    let s_done = eng.tick(4_000);
    assert_eq!(s_done.active_waveform, WaveformKind::None);
    assert!(s_done.on);
    assert_eq!(s_done.brightness_pct, 85);
    assert_eq!(s_done.color_temp_kelvin, 5200);
}

#[test]
fn fixed_slot_pw_kernel_scheduler_orders_by_deadline_then_priority() {
    let mut sched = KernelScheduler::<4>::new();
    let mut trace = [0usize; 8];
    let mut n = 0usize;

    let low_periodic = sched
        .spawn_periodic(Priority(10), 20, 20)
        .expect("slot 0 available");
    let high_periodic = sched
        .spawn_periodic(Priority(50), 20, 20)
        .expect("slot 1 available");
    let oneshot = sched
        .spawn_periodic(Priority(99), 10, 0)
        .expect("slot 2 available");

    let count = sched.advance_and_dispatch(40, 16, |id, _at| {
        trace[n] = id.0 + 1;
        n += 1;
    });
    assert_eq!(count, 5);
    // t=10: oneshot(3); t=20: high(2) then low(1); t=40: high(2) then low(1)
    assert_eq!(&trace[..5], &[3, 2, 1, 2, 1]);
    assert_eq!(sched.run_count(oneshot), 1);
    assert_eq!(sched.run_count(high_periodic), 2);
    assert_eq!(sched.run_count(low_periodic), 2);
    assert!(sched.cancel(low_periodic));

    // Spawning a new task into a freed slot must not allow a stale TaskId handle to cancel it!
    let replacement = sched
        .spawn_periodic(Priority(30), 20, 20)
        .expect("recycled slot 0 available");
    assert!(!sched.cancel(low_periodic));
    assert!(sched.cancel(replacement));
}

#[test]
fn c_abi_ffi_surface_rejects_null_and_drives_waveforms() {
    assert!(dlight_rust_engine_size() <= OPAQUE_STORAGE_BYTES);
    assert!(dlight_rust_engine_align() <= OPAQUE_STORAGE_ALIGN);
    let mut eng = KernelLightEngine::new();
    let mut frame = eng.current_frame();
    let mut wf_frame: HardwarePwmFrame = frame;

    // SAFETY: All non-null pointers below point to stack-allocated, properly aligned locals.
    unsafe {
        assert!(!dlight_rust_engine_init(ptr::null_mut()));
        assert!(dlight_rust_engine_init(&mut eng));

        assert!(!dlight_rust_engine_set_steady(
            ptr::null_mut(),
            true,
            true,
            false,
            0,
            false,
            0,
            &mut frame
        ));
        assert!(dlight_rust_engine_set_steady(
            &mut eng, true, true, true, 70, true, 5000, &mut frame
        ));
        assert!(frame.on);
        assert_eq!(frame.brightness_pct, 70);
        assert_eq!(frame.color_temp_kelvin, 5000);

        assert!(dlight_rust_engine_start_waveform(
            &mut eng,
            2, // DoublePulse
            6000,
            100,
            600,
            1,
            &mut wf_frame
        ));
        assert_eq!(wf_frame.active_waveform, WaveformKind::DoublePulse);
        assert!(dlight_rust_engine_tick(&mut eng, 600, &mut wf_frame));
        assert_eq!(wf_frame.active_waveform, WaveformKind::None);
        assert_eq!(wf_frame.color_temp_kelvin, 5000);
    }
}

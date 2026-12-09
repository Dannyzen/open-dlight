// Copyright 2026 The open-dlight Authors
// SPDX-License-Identifier: Apache-2.0
//
// `#![no_std]` memory-safe kernel scheduler & tunable-white choreography core
// modeled on Pigweed's `@pigweed//pw_kernel` architecture for Google dLight (GED7).

#![no_std]
#![deny(unsafe_op_in_unsafe_fn)]

/// Fixed-footprint, zero-heap cooperative/periodic tick scheduler modeled on
/// `@pigweed//pw_kernel`'s `TimerQueue` and priority task table.
///
/// Contains zero `unsafe` code (`#[forbid(unsafe_code)]`).
#[forbid(unsafe_code)]
pub mod scheduler {
    #[derive(Clone, Copy, Debug, PartialEq, Eq)]
    pub struct TaskId(pub usize, u32);

    #[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord)]
    pub struct Priority(pub u8);

    #[derive(Clone, Copy)]
    struct TaskSlot {
        active: bool,
        generation: u32,
        priority: Priority,
        period_ms: u32,
        next_deadline_ms: u64,
        run_count: u64,
    }

    impl TaskSlot {
        const EMPTY: Self = Self {
            active: false,
            generation: 0,
            priority: Priority(0),
            period_ms: 0,
            next_deadline_ms: 0,
            run_count: 0,
        };
    }

    /// Deterministic fixed-capacity scheduler (`MAX_TASKS` compile-time slots).
    /// Higher `Priority` values run first when deadlines tie; ties at equal
    /// priority break deterministically by `TaskId`.
    pub struct KernelScheduler<const MAX_TASKS: usize> {
        now_ms: u64,
        slots: [TaskSlot; MAX_TASKS],
    }

    impl<const MAX_TASKS: usize> Default for KernelScheduler<MAX_TASKS> {
        fn default() -> Self {
            Self::new()
        }
    }

    impl<const MAX_TASKS: usize> KernelScheduler<MAX_TASKS> {
        #[must_use]
        pub const fn new() -> Self {
            Self {
                now_ms: 0,
                slots: [TaskSlot::EMPTY; MAX_TASKS],
            }
        }

        #[must_use]
        pub const fn now_ms(&self) -> u64 {
            self.now_ms
        }

        /// Registers a periodic or one-shot (`period_ms == 0`) task in the first
        /// free static slot.
        pub fn spawn_periodic(
            &mut self,
            priority: Priority,
            initial_delay_ms: u32,
            period_ms: u32,
        ) -> Option<TaskId> {
            for (idx, slot) in self.slots.iter_mut().enumerate() {
                if !slot.active {
                    let next_gen = slot.generation.wrapping_add(1);
                    *slot = TaskSlot {
                        active: true,
                        generation: next_gen,
                        priority,
                        period_ms,
                        next_deadline_ms: self.now_ms.saturating_add(u64::from(initial_delay_ms)),
                        run_count: 0,
                    };
                    return Some(TaskId(idx, next_gen));
                }
            }
            None
        }

        pub fn cancel(&mut self, id: TaskId) -> bool {
            if let Some(slot) = self.slots.get_mut(id.0)
                && slot.active
                && slot.generation == id.1
            {
                slot.active = false;
                return true;
            }
            false
        }

        #[must_use]
        pub fn run_count(&self, id: TaskId) -> u64 {
            self.slots
                .get(id.0)
                .map_or(0, |s| if s.generation == id.1 { s.run_count } else { 0 })
        }

        /// Advances monotonic kernel clock by `dt_ms` and invokes `on_ready(TaskId, now_ms)`
        /// in deadline + priority order up to `max_dispatches` bounded steps.
        pub fn advance_and_dispatch<F>(
            &mut self,
            dt_ms: u32,
            max_dispatches: usize,
            mut on_ready: F,
        ) -> usize
        where
            F: FnMut(TaskId, u64),
        {
            self.now_ms = self.now_ms.saturating_add(u64::from(dt_ms));
            let mut dispatched = 0usize;

            while dispatched < max_dispatches {
                let mut best_idx: Option<usize> = None;
                for (idx, slot) in self.slots.iter().enumerate() {
                    if !slot.active || slot.next_deadline_ms > self.now_ms {
                        continue;
                    }
                    let take = match best_idx {
                        None => true,
                        Some(cur_idx) => {
                            let cur = &self.slots[cur_idx];
                            slot.next_deadline_ms < cur.next_deadline_ms
                                || (slot.next_deadline_ms == cur.next_deadline_ms
                                    && slot.priority > cur.priority)
                        }
                    };
                    if take {
                        best_idx = Some(idx);
                    }
                }

                let Some(idx) = best_idx else {
                    break;
                };

                let fire_at = self.slots[idx].next_deadline_ms;
                let task_gen = self.slots[idx].generation;
                self.slots[idx].run_count = self.slots[idx].run_count.saturating_add(1);
                let period = self.slots[idx].period_ms;
                if period == 0 {
                    self.slots[idx].active = false;
                } else if let Some(next_dl) = fire_at.checked_add(u64::from(period)) {
                    self.slots[idx].next_deadline_ms = next_dl;
                } else {
                    self.slots[idx].active = false;
                }

                on_ready(TaskId(idx, task_gen), fire_at);
                dispatched += 1;
            }

            dispatched
        }
    }
}

/// Safe (`#[forbid(unsafe_code)]`) 14W constant-power tunable-white mixer and
/// integer-only temporal choreography engine for GED7 (`GPIO 32` Cool / `GPIO 33` Warm).
#[forbid(unsafe_code)]
pub mod engine {
    pub const MIN_KELVIN: u16 = 2600;
    pub const MAX_KELVIN: u16 = 6000;
    /// Factory-verified 14W thermal envelope across all 35 Google_Lamp LUTs (`tid=0..34`).
    pub const MAX_COMBINED_PERMILLE: u16 = 1050;
    /// 20 kHz high-speed `LEDC_TIMER_0` 10-bit maximum duty (`(1 << 10) - 1`).
    pub const MAX_LEDC_10BIT: u16 = 1023;

    #[repr(u8)]
    #[derive(Clone, Copy, Debug, PartialEq, Eq)]
    pub enum WaveformKind {
        None = 0,
        Breathe = 1,
        DoublePulse = 2,
        Candle = 3,
        PomodoroWarmdown = 4,
        Sunrise = 5,
    }

    impl WaveformKind {
        #[must_use]
        pub const fn from_u8(raw: u8) -> Self {
            match raw {
                1 => Self::Breathe,
                2 => Self::DoublePulse,
                3 => Self::Candle,
                4 => Self::PomodoroWarmdown,
                5 => Self::Sunrise,
                _ => Self::None,
            }
        }
    }

    #[repr(C)]
    #[derive(Clone, Copy, Debug, PartialEq, Eq)]
    pub struct HardwarePwmFrame {
        pub on: bool,
        pub brightness_pct: u8,
        pub color_temp_kelvin: u16,
        pub slider_0_100: u8,
        pub warm_permille: u16,
        pub cool_permille: u16,
        pub ledc_warm_10bit: u16,
        pub ledc_cool_10bit: u16,
        pub active_waveform: WaveformKind,
    }

    #[derive(Clone, Copy)]
    struct SteadyState {
        on: bool,
        brightness_pct: u8,
        color_temp_kelvin: u16,
    }

    #[derive(Clone, Copy)]
    struct ActiveWaveform {
        kind: WaveformKind,
        target_kelvin: u16,
        peak_brightness_pct: u8,
        period_ms: u32,
        cycles_limit: u16,
        elapsed_ms: u64,
        lfsr: u32,
    }

    #[must_use]
    pub const fn clamp_kelvin(kelvin: u16) -> u16 {
        if kelvin < MIN_KELVIN {
            MIN_KELVIN
        } else if kelvin > MAX_KELVIN {
            MAX_KELVIN
        } else {
            kelvin
        }
    }

    #[must_use]
    pub const fn kelvin_to_slider(kelvin: u16) -> u8 {
        let clamped = clamp_kelvin(kelvin);
        let num = (MAX_KELVIN - clamped) as u32 * 100 + 1700;
        (num / (MAX_KELVIN - MIN_KELVIN) as u32) as u8
    }

    #[must_use]
    pub const fn slider_to_kelvin(slider_0_100: u8) -> u16 {
        let clamped = if slider_0_100 > 100 {
            100
        } else {
            slider_0_100
        };
        let drop = (clamped as u32 * (MAX_KELVIN - MIN_KELVIN) as u32 + 50) / 100;
        MAX_KELVIN - drop as u16
    }

    /// Enforces the 14W `warm + cool <= 1050` permille hardware safety invariant and
    /// maps permille to `10-bit` (`0..=1023`) `20 kHz` `LEDC` duty registers.
    #[must_use]
    pub const fn clamp_thermal_and_map_ledc(
        raw_warm_permille: u16,
        raw_cool_permille: u16,
    ) -> (u16, u16, u16, u16) {
        let sum = raw_warm_permille as u32 + raw_cool_permille as u32;
        let (warm, cool) = if sum > MAX_COMBINED_PERMILLE as u32 {
            let w = (raw_warm_permille as u32 * MAX_COMBINED_PERMILLE as u32) / sum;
            let c = (raw_cool_permille as u32 * MAX_COMBINED_PERMILLE as u32) / sum;
            (w as u16, c as u16)
        } else {
            (raw_warm_permille, raw_cool_permille)
        };

        let ledc_w = permille_to_ledc_10bit(warm);
        let ledc_c = permille_to_ledc_10bit(cool);
        (warm, cool, ledc_w, ledc_c)
    }

    #[must_use]
    pub const fn permille_to_ledc_10bit(permille: u16) -> u16 {
        if permille == 0 {
            return 0;
        }
        let scaled = (permille as u32 * 1024) / 1000;
        if scaled == 0 {
            1
        } else if scaled > MAX_LEDC_10BIT as u32 {
            MAX_LEDC_10BIT
        } else {
            scaled as u16
        }
    }

    /// Cubic smoothstep `3*t^2 - 2*t^3` for `t` in `0..=1000` -> `0..=1000`.
    #[must_use]
    const fn smoothstep_permille(t_0_1000: u32) -> u32 {
        let t = if t_0_1000 > 1000 {
            1000
        } else {
            t_0_1000 as u64
        };
        let t2 = (t * t) / 1000;
        let t3 = (t2 * t) / 1000;
        (3 * t2).saturating_sub(2 * t3) as u32
    }

    #[must_use]
    fn synthesize_frame(
        on: bool,
        brightness_pct: u8,
        kelvin: u16,
        luma_override_permille: Option<u16>,
        active_waveform: WaveformKind,
    ) -> HardwarePwmFrame {
        let bri = brightness_pct.min(100);
        let clamped_k = clamp_kelvin(kelvin);
        let slider = kelvin_to_slider(clamped_k);

        if !on || (bri == 0 && luma_override_permille.unwrap_or(0) == 0) {
            return HardwarePwmFrame {
                on,
                brightness_pct: bri,
                color_temp_kelvin: clamped_k,
                slider_0_100: slider,
                warm_permille: 0,
                cool_permille: 0,
                ledc_warm_10bit: 0,
                ledc_cool_10bit: 0,
                active_waveform,
            };
        }

        let base_permille = match luma_override_permille {
            Some(p) => u32::from(p.min(1000)),
            None => {
                let quad = (u32::from(bri) * u32::from(bri) * 1000 + 5000) / 10000;
                if bri > 0 && quad == 0 { 1 } else { quad }
            }
        };

        // Match factory LUT mid-Kelvin constant-lumen boost (up to 1.05x at 4300K,
        // strictly bounded by `MAX_COMBINED_PERMILLE = 1050`).
        let warm_ratio = u32::from(slider);
        let cool_ratio = 100u32 - warm_ratio;
        let mid_balance = warm_ratio.min(cool_ratio); // 0..=50
        let boosted_total = (base_permille * (1000 + mid_balance)) / 1000;

        let raw_warm = ((boosted_total * warm_ratio + 50) / 100) as u16;
        let raw_cool = ((boosted_total * cool_ratio + 50) / 100) as u16;
        let (warm_permille, cool_permille, ledc_warm_10bit, ledc_cool_10bit) =
            clamp_thermal_and_map_ledc(raw_warm, raw_cool);

        HardwarePwmFrame {
            on,
            brightness_pct: bri,
            color_temp_kelvin: clamped_k,
            slider_0_100: slider,
            warm_permille,
            cool_permille,
            ledc_warm_10bit,
            ledc_cool_10bit,
            active_waveform,
        }
    }

    pub struct KernelLightEngine {
        steady: SteadyState,
        waveform: Option<ActiveWaveform>,
        frame: HardwarePwmFrame,
    }

    impl Default for KernelLightEngine {
        fn default() -> Self {
            Self::new()
        }
    }

    impl KernelLightEngine {
        #[must_use]
        pub const fn new() -> Self {
            let k = 4000u16;
            let slider = kelvin_to_slider(k);
            Self {
                steady: SteadyState {
                    on: false,
                    brightness_pct: 50,
                    color_temp_kelvin: k,
                },
                waveform: None,
                frame: HardwarePwmFrame {
                    on: false,
                    brightness_pct: 50,
                    color_temp_kelvin: k,
                    slider_0_100: slider,
                    warm_permille: 0,
                    cool_permille: 0,
                    ledc_warm_10bit: 0,
                    ledc_cool_10bit: 0,
                    active_waveform: WaveformKind::None,
                },
            }
        }

        #[must_use]
        pub const fn current_frame(&self) -> HardwarePwmFrame {
            self.frame
        }

        /// Applies an off-safe steady-state update and cancels any running waveform.
        pub fn set_steady_state(
            &mut self,
            on: Option<bool>,
            brightness_pct: Option<u8>,
            kelvin: Option<u16>,
        ) -> HardwarePwmFrame {
            if let Some(v) = on {
                self.steady.on = v;
            }
            if let Some(b) = brightness_pct {
                self.steady.brightness_pct = b.min(100);
            }
            if let Some(k) = kelvin {
                self.steady.color_temp_kelvin = clamp_kelvin(k);
            }
            self.waveform = None;
            self.frame = synthesize_frame(
                self.steady.on,
                self.steady.brightness_pct,
                self.steady.color_temp_kelvin,
                None,
                WaveformKind::None,
            );
            self.frame
        }

        /// Starts a non-blocking temporal waveform (`cycles == 0` runs continuously until
        /// cancelled; `cycles > 0` restores `self.steady` upon completion, except `Sunrise`
        /// which lands on the target morning state).
        pub fn start_waveform(
            &mut self,
            kind: WaveformKind,
            target_kelvin: u16,
            peak_brightness_pct: u8,
            period_ms: u32,
            cycles: u16,
        ) -> HardwarePwmFrame {
            if kind == WaveformKind::None {
                self.waveform = None;
                self.frame = synthesize_frame(
                    self.steady.on,
                    self.steady.brightness_pct,
                    self.steady.color_temp_kelvin,
                    None,
                    WaveformKind::None,
                );
                return self.frame;
            }

            let safe_period = period_ms.max(200);
            let safe_peak = peak_brightness_pct.clamp(1, 100);
            let safe_kelvin = clamp_kelvin(target_kelvin);
            self.waveform = Some(ActiveWaveform {
                kind,
                target_kelvin: safe_kelvin,
                peak_brightness_pct: safe_peak,
                period_ms: safe_period,
                cycles_limit: cycles,
                elapsed_ms: 0,
                lfsr: 0xACE1_2026,
            });
            self.evaluate_waveform()
        }

        /// Advances active waveform by `dt_ms` using deterministic integer math.
        pub fn tick(&mut self, dt_ms: u32) -> HardwarePwmFrame {
            let Some(mut wf) = self.waveform else {
                return self.frame;
            };

            wf.elapsed_ms = wf.elapsed_ms.saturating_add(u64::from(dt_ms));
            // Advance Galois LFSR for deterministic candle shimmer
            let lsb = wf.lfsr & 1;
            wf.lfsr >>= 1;
            if lsb != 0 {
                wf.lfsr ^= 0xB400_0001;
            }

            if wf.cycles_limit > 0 {
                let total_budget = u64::from(wf.period_ms) * u64::from(wf.cycles_limit);
                if wf.elapsed_ms >= total_budget {
                    self.waveform = None;
                    if wf.kind == WaveformKind::Sunrise || wf.kind == WaveformKind::PomodoroWarmdown
                    {
                        self.steady.on = true;
                        self.steady.brightness_pct = wf.peak_brightness_pct;
                        self.steady.color_temp_kelvin = wf.target_kelvin;
                    }
                    self.frame = synthesize_frame(
                        self.steady.on,
                        self.steady.brightness_pct,
                        self.steady.color_temp_kelvin,
                        None,
                        WaveformKind::None,
                    );
                    return self.frame;
                }
            }

            self.waveform = Some(wf);
            self.evaluate_waveform()
        }

        fn evaluate_waveform(&mut self) -> HardwarePwmFrame {
            let Some(wf) = self.waveform else {
                return self.frame;
            };

            let phase_ms = (wf.elapsed_ms % u64::from(wf.period_ms)) as u32;
            let phase_1000 = ((u64::from(phase_ms) * 1000) / u64::from(wf.period_ms)) as u32;
            let peak_permille =
                ((u32::from(wf.peak_brightness_pct) * u32::from(wf.peak_brightness_pct) * 1000
                    + 5000)
                    / 10000)
                    .max(10);

            let (bri_pct, kelvin, luma_permille) = match wf.kind {
                WaveformKind::None => (
                    self.steady.brightness_pct,
                    self.steady.color_temp_kelvin,
                    None,
                ),
                WaveformKind::Breathe => {
                    let tri = if phase_1000 < 500 {
                        phase_1000 * 2
                    } else {
                        (1000 - phase_1000) * 2
                    };
                    let eased = smoothstep_permille(tri);
                    let floor = (peak_permille * 12) / 100;
                    let cur = floor + ((peak_permille - floor) * eased) / 1000;
                    let pct = ((wf.peak_brightness_pct as u32 * (120 + (880 * eased) / 1000))
                        / 1000)
                        .clamp(1, 100) as u8;
                    (pct, wf.target_kelvin, Some(cur as u16))
                }
                WaveformKind::DoublePulse => {
                    // Beat 1: 0..200 (peak at 100), Valley: 200..320, Beat 2: 320..520 (peak at 420), Settle: 520..1000
                    let env_1000 = if phase_1000 < 200 {
                        let d = phase_1000.abs_diff(100);
                        smoothstep_permille(1000 - d * 10)
                    } else if (320..520).contains(&phase_1000) {
                        let d = phase_1000.abs_diff(420);
                        smoothstep_permille(1000 - d * 10)
                    } else {
                        0
                    };
                    let valley = (peak_permille * 12) / 100;
                    let cur = valley + ((peak_permille - valley) * env_1000) / 1000;
                    let pct = ((wf.peak_brightness_pct as u32 * (150 + (850 * env_1000) / 1000))
                        / 1000)
                        .clamp(1, 100) as u8;
                    (pct, wf.target_kelvin, Some(cur as u16))
                }
                WaveformKind::Candle => {
                    let jitter = wf.lfsr & 0xFF; // 0..255
                    let scale_1000 = 650 + (jitter * 350) / 255;
                    let cur = ((peak_permille * scale_1000) / 1000).max(2);
                    let k_shift = ((wf.lfsr >> 8) & 0xFF) as u16;
                    let k = clamp_kelvin(wf.target_kelvin.saturating_add(k_shift % 220));
                    (wf.peak_brightness_pct, k, Some(cur as u16))
                }
                WaveformKind::PomodoroWarmdown => {
                    let start_k = 5600u32;
                    let end_k = u32::from(wf.target_kelvin);
                    let cur_k = if start_k >= end_k {
                        start_k - ((start_k - end_k) * phase_1000) / 1000
                    } else {
                        start_k + ((end_k - start_k) * phase_1000) / 1000
                    };
                    (
                        wf.peak_brightness_pct,
                        cur_k as u16,
                        Some(peak_permille as u16),
                    )
                }
                WaveformKind::Sunrise => {
                    let eased = smoothstep_permille(phase_1000);
                    let cur = (1 + ((peak_permille.saturating_sub(1)) * eased) / 1000).max(1);
                    let start_k = u32::from(MIN_KELVIN);
                    let end_k = u32::from(wf.target_kelvin.max(MIN_KELVIN));
                    let cur_k = start_k + ((end_k - start_k) * eased) / 1000;
                    let pct =
                        ((u32::from(wf.peak_brightness_pct) * eased) / 1000).clamp(1, 100) as u8;
                    (pct, cur_k as u16, Some(cur as u16))
                }
            };

            self.frame = synthesize_frame(true, bri_pct, kelvin, luma_permille, wf.kind);
            self.frame
        }
    }
}

/// Optional C ABI bridge (`include/dlight_pw_kernel_core.h`) so standalone C/C++
/// targets (`ESP32` Xtensa via `esp-rs` or host simulators) can call directly
/// into `KernelLightEngine`.
#[cfg(feature = "ffi")]
pub mod ffi {
    use crate::engine::{HardwarePwmFrame, KernelLightEngine, WaveformKind};
    use core::mem::{align_of, size_of};

    /// Matches `DLightKernelLightEngineOpaque` (`uint64_t _opaque[8]`) in C header.
    pub const OPAQUE_STORAGE_BYTES: usize = 64;
    pub const OPAQUE_STORAGE_ALIGN: usize = 8;

    const _: () = {
        assert!(size_of::<KernelLightEngine>() <= OPAQUE_STORAGE_BYTES);
        assert!(align_of::<KernelLightEngine>() <= OPAQUE_STORAGE_ALIGN);
    };

    #[unsafe(no_mangle)]
    pub extern "C" fn dlight_rust_engine_size() -> usize {
        size_of::<KernelLightEngine>()
    }

    #[unsafe(no_mangle)]
    pub extern "C" fn dlight_rust_engine_align() -> usize {
        align_of::<KernelLightEngine>()
    }

    /// # Safety
    /// `out_engine` must be null or point to valid, aligned, writable storage for `KernelLightEngine`.
    #[unsafe(no_mangle)]
    pub unsafe extern "C" fn dlight_rust_engine_init(out_engine: *mut KernelLightEngine) -> bool {
        if out_engine.is_null() {
            return false;
        }
        // SAFETY: Caller guarantees `out_engine` points to valid, aligned, writable
        // storage for `KernelLightEngine`.
        unsafe {
            out_engine.write(KernelLightEngine::new());
        }
        true
    }

    /// # Safety
    /// `engine` and `out_frame` must be null or point to valid, non-aliasing, aligned storage.
    #[unsafe(no_mangle)]
    pub unsafe extern "C" fn dlight_rust_engine_set_steady(
        engine: *mut KernelLightEngine,
        has_on: bool,
        on: bool,
        has_brightness: bool,
        brightness_pct: u8,
        has_kelvin: bool,
        kelvin: u16,
        out_frame: *mut HardwarePwmFrame,
    ) -> bool {
        if engine.is_null() || out_frame.is_null() {
            return false;
        }
        // SAFETY: Validated non-null pointers provided by C/C++ caller.
        let eng = unsafe { &mut *engine };
        let frame = eng.set_steady_state(
            has_on.then_some(on),
            has_brightness.then_some(brightness_pct),
            has_kelvin.then_some(kelvin),
        );
        // SAFETY: `out_frame` is non-null and `HardwarePwmFrame` is `#[repr(C)]`.
        unsafe {
            out_frame.write(frame);
        }
        true
    }

    /// # Safety
    /// `engine` and `out_frame` must be null or point to valid, non-aliasing, aligned storage.
    #[unsafe(no_mangle)]
    pub unsafe extern "C" fn dlight_rust_engine_start_waveform(
        engine: *mut KernelLightEngine,
        waveform_kind: u8,
        target_kelvin: u16,
        peak_brightness_pct: u8,
        period_ms: u32,
        cycles: u16,
        out_frame: *mut HardwarePwmFrame,
    ) -> bool {
        if engine.is_null() || out_frame.is_null() {
            return false;
        }
        // SAFETY: Validated non-null pointers provided by C/C++ caller.
        let eng = unsafe { &mut *engine };
        let frame = eng.start_waveform(
            WaveformKind::from_u8(waveform_kind),
            target_kelvin,
            peak_brightness_pct,
            period_ms,
            cycles,
        );
        // SAFETY: `out_frame` is non-null and `HardwarePwmFrame` is `#[repr(C)]`.
        unsafe {
            out_frame.write(frame);
        }
        true
    }

    /// # Safety
    /// `engine` and `out_frame` must be null or point to valid, non-aliasing, aligned storage.
    #[unsafe(no_mangle)]
    pub unsafe extern "C" fn dlight_rust_engine_tick(
        engine: *mut KernelLightEngine,
        dt_ms: u32,
        out_frame: *mut HardwarePwmFrame,
    ) -> bool {
        if engine.is_null() || out_frame.is_null() {
            return false;
        }
        // SAFETY: Validated non-null pointers provided by C/C++ caller.
        let eng = unsafe { &mut *engine };
        let frame = eng.tick(dt_ms);
        // SAFETY: `out_frame` is non-null and `HardwarePwmFrame` is `#[repr(C)]`.
        unsafe {
            out_frame.write(frame);
        }
        true
    }
}

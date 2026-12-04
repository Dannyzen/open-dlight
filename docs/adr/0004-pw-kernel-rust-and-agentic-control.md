# ADR-0004: Pigweed `pw_kernel` (Rust `#![no_std]`) Architecture & Agentic Lamp Control

- **Status:** Accepted
- **Date:** 2026-12-04

## Context

1. Upstream Pigweed (`@pigweed` pinned in `MODULE.bazel`) ships **`@pigweed//pw_kernel`**, a memory-safe `#![no_std]` Rust microkernel providing static-footprint scheduling, spinlocks/events, and hardware memory protection (`arch/arm_cortex_m`, `arch/riscv` including `qemu_virt_riscv32` and `ESP32-C3`/`C6`, and `arch/host`).
2. Physical Google `dLight` (`GED7` / `GLAMP001`) units use an **Espressif `ESP32` (`Xtensa LX6`)** dual-core Wi-Fi/BLE SoC paired with a Megawin `MG84FL54BD` USB HID bridge (`UART1` `GPIO 18/5`) and a `14W` dual-channel tunable-white LED array (`GPIO 32` `6000K` Cool + `GPIO 33` `2600K` Warm on `20 kHz` `10-bit` `LEDC`).
3. Upstream LLVM / mainline `rustc` targets `riscv32imc-unknown-none-elf` and `thumbv7em-none-eabihf` out of the box, whereas `xtensa-esp32-none-elf` requires Espressif's `esp-rs` compiler fork, and `@pigweed//pw_kernel` does not yet ship an `arch/xtensa` port.
4. Meanwhile, developers want AI agents (Antigravity, Gemini CLI, Claude Desktop, Hermes, CI hooks) to drive the lamp safely as an ambient peripheral without cloud latency or risk of exceeding the `14W` (`1,050`-permille) factory thermal power envelope.

## Decision

1. **Ship `rust/dlight_pw_kernel_core` (`#![no_std]`, `#[forbid(unsafe_code)]` core):**
   - Implement the deterministic priority/deadline tick scheduler (`KernelScheduler<MAX_TASKS>`), the `14W` (`warm + cool <= 1050` permille) constant-power thermal guard, `10-bit` `20 kHz` `LEDC` mapper, and integer-only temporal waveform synthesizer (`Breathe`, `DoublePulse`, `Candle`, `PomodoroWarmdown`, `Sunrise`) in a zero-dependency `#![no_std]` Rust crate with a `#[repr(C)]` FFI header (`include/dlight_pw_kernel_core.h`).
   - Keep C++20 `modules/lighting_engine` mathematically bit-identical to `dlight_pw_kernel_core::engine` so stock Bazel/ESP-IDF `v5.3.2` container builds work hermetically without requiring an external `esp-rs` fork, while `esp-rs` (`cargo +esp build --target xtensa-esp32-none-elf`) or RISC-V `@pigweed//pw_kernel` builds link `dlight_pw_kernel_core` directly.
2. **Define the `@pigweed//pw_kernel` Upstream Port Path:**
   - **RISC-V Drop-in Today (`qemu_virt_riscv32` / `ESP32-C3` / `ESP32-C6`):** `dlight_pw_kernel_core` compiles unmodified on `riscv32imc-unknown-none-elf` on top of `@pigweed//pw_kernel/kernel:kernel`.
   - **Xtensa LX6 Native Kernel Port (`arch/xtensa`):** Adding `pw_kernel/arch/xtensa` requires implementing `ArchInterface` (`SpinLock` via `S32C1I` / `RSIL`, context switch frame for windowed ABI `PS.WOE` `a0..a15`, and `CCOUNT`/`CCOMPARE0` tick timer ISR) compiled under `esp-rs`.
3. **Expose First-Class Agentic Control (`open-dlight mcp` + HTTP `:3380` + USB `0x55AA`):**
   - Provide a zero-dependency Model Context Protocol (`MCP`) stdio server (`open-dlight mcp`) and `open-dlight fx` CLI translating high-level semantic agent states (`thinking_warm_breathe`, `needs_approval_amber_pulse`, `task_complete_cool_chime`, `ci_failed_alert`, `focus_daylight_5200k`, `wind_down_2700k`) into safe Tunable-White (`2600K..6000K`) + temporal waveform commands over either standalone HTTP `:3380` (`60 Hz` on-device hardware PWM) or stock/standalone USB HID `0x55AA`.

## Consequences

- Zero dynamic memory allocation, zero floating-point math, and compile-time memory safety in the lighting/scheduling core.
- Immediate agentic utility on **both** stock `Google_Lamp` `v3.0.4` (over USB HID `0x55AA`) and standalone `open_dlight_ged7` (`ota_1` over Wi-Fi `:3380` + USB `0x55AA`).
- Guaranteed `14W` thermal safety (`warm_permille + cool_permille <= 1050`) even under malformed agent inputs.

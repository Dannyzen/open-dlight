# `open-dlight`

[![CI](https://github.com/Dannyzen/open-dlight/actions/workflows/ci.yml/badge.svg)](https://github.com/Dannyzen/open-dlight/actions/workflows/ci.yml)
[![License: Apache-2.0](https://img.shields.io/badge/License-Apache_2.0-blue.svg)](LICENSE)
[![Python 3.11+](https://img.shields.io/badge/Python-3.11%2B%20(zero%20deps)-3776AB.svg)](py/)
[![Rust no_std](https://img.shields.io/badge/Rust-%23!%5Bno__std%5D%20pw__kernel-DEA584.svg)](rust/dlight_pw_kernel_core/)
[![ESP-IDF v5.3.2](https://img.shields.io/badge/ESP--IDF-v5.3.2%20%2B%20QEMU-E7352C.svg)](targets/esp32_ged7/)

Open-source **Google Pigweed + `#![no_std]` Rust firmware**, **AI Agent MCP Server & Python SDK**, **Google Home Local SDK bridge**, and **Chrome WebHID / WebSerial Studio** for the **Google `dLight`** smart desk lamp (`Model GED7` / `GLAMP001`, FCC ID `2AVY2GED7`, USB `0x18d1:0x800b`).

Originally engineered inside Google for hybrid-work video lighting and distributed exclusively to Googlers, the `dLight` pairs a high-CRI (`>90`) `14W` dual-channel tunable-white LED array (`2600K–6000K`), dual capacitive touch sliders (`WTC401`), an `8051` USB HID bridge (`Megawin MG84FL54BD`), and an `ESP32-D0WD-V3` Wi-Fi/BLE SoC. **`open-dlight`** unlocks the entire lamp—on stock firmware over USB or standalone over Wi-Fi—with zero cloud dependencies and lossless Dual-OTA preservation of Google's factory firmware in `ota_0`.

---

## System Architecture

```mermaid
flowchart LR
  subgraph Hosts["Local Controllers (Zero Cloud)"]
    MCP["AI Agents (MCP stdio)\nClaude / Gemini / Antigravity / Cursor"]
    CLI["open-dlight Python CLI\n& Calendar Watcher (.ics / JSON)"]
    WEB["Chrome WebHID Studio\n& WebSerial Safe Installer"]
    GH["Google Home / Nest Hub\nLocal Home SDK (LAN)"]
    PH["Android / BLE Phone\nSit-to-Wake Presence"]
  end

  subgraph GED7["Google dLight Hardware (GED7 / GLAMP001)"]
    MW["Megawin MG84FL54BD\nUSB HID 0x18d1:0x800b\n0x55AA + CRC-16/XMODEM"]
    ESP["ESP32-D0WD-V3 (4 MiB Flash)\nota_0: Stock Google v3.0.4 (preserved)\nota_1: open_dlight v0.4.0 (Pigweed + Rust)"]
    LED["20 kHz 10-bit LEDC\nGPIO 33 Warm (2600K) + GPIO 32 Cool (6000K)\n<= 1,050 permille (14W Thermal Cap)"]
    TCH["Dual WTC401 Touch Bar\n+ GPIO 13 3s Pinhole Rollback"]
  end

  MCP & CLI <-->|"HTTP :3380 (/api/state, /api/touch, /api/ota)"| ESP
  CLI & WEB <-->|"USB HID 0x55AA (0x0710..0x0752)"| MW
  MW <-->|"UART1 115200 (GPIO 18/5)"| ESP
  GH <-->|"_ged7._tcp :5353 + UDP :9478 + TCP :3333"| ESP
  PH -.->|"NimBLE Passive RSSI + LAN TCP Probe"| ESP
  ESP --> LED
  TCH --> ESP
```

---

## Key Capabilities

| Capability | Surface | How It Works |
| :--- | :--- | :--- |
| **Physical "Tap-to-Approve" for AI Agents** | `dlight_wait_for_touch` / `open-dlight wait-touch` / `GET /api/touch` | Pulses `2600K` warm amber when an agent needs human sign-off; tap power or swipe up to **Approve** (`6000K` chime), or swipe down (`<= 20%`) to **Reject**, then restores prior light state. |
| **Continuous Kelvin Rolls & `50 Hz` Waveforms** | `dlight_roll_spectrum` / `dlight_signal_agent_event` / `POST /api/state` | Smoothly rolls across `2600K <-> 6000K` or runs non-blocking hardware waveforms (`breathe`, `double_pulse`, `sunrise`, `candle_idle`, `meeting_warning_5m`). |
| **Live 5-Minute Calendar Meeting Warning** | `open-dlight calendar-watch` | Watches RFC 5545 `.ics` feeds/files or Outlook/Google Calendar JSON and triggers a deduplicated 3-breath `4800K` heads-up 5 minutes before meetings start. |
| **BLE + Zero-App Android "Sit-to-Wake"** | `dlight_configure_presence` / `open-dlight presence` / `POST /api/presence` | Combines passive NimBLE advertisement RSSI filtering with zero-app local Wi-Fi phone reachability (`phone_ip`) to wake via a `3s` `Sunrise` and auto-power off when idle. |
| **Automatic Google Home Reconnection** | `_ged7._tcp.local.` (`:5353`), `UDP :9478`, `TCP :3333` | Reads `GL_MAC` and `GL_DID` read-only from `factory_nvs` (`0x340000`) so Nest speakers/hubs and the Google Home app control `open_dlight` seamlessly over LAN. |
| **Screwdriver-Free & Cable-Free Dual-OTA** | `open-dlight wifi-ota` / `POST /api/ota` | Bootstraps from stock `v3.0.4` into `ota_1` without opening the base, supports wireless HTTP OTA upgrades in ~6s, and includes a `60s` deadman guard + `3s` pinhole rollback to `ota_0`. |
| **Stock USB HID + `0x0741` Tunnel** | `py/` SDK & `web/` WebHID Studio | Full `0x55AA` + `CRC-16/XMODEM` support (`0x0701` info, off-safe `0x0710` set, `0x0712` ~2ms touch stream, `0x0713..0x0715` 35-table 16-bit PWM LUTs, `0x0741` Wi-Fi provisioning). |

> [!WARNING]
> **Electrical & DFU Safety:** Always unplug the `24V` barrel brick before connecting a direct unisolated USB-C cable to your computer (or place an `ADuM3160` `12 Mb/s` galvanic USB isolator inline). Never transmit HID Feature Report `0x40` (`MG84FL54BD` ISP DFU trigger—blocked fail-closed in our codecs). See [`docs/hardware/safety_and_teardown.md`](docs/hardware/safety_and_teardown.md).

---

## Quickstart

### 1. Python CLI & SDK (`py/` — Linux, macOS & Windows)

- **macOS & Linux:** Zero runtime dependencies (`IOKit` on macOS; `/dev/hidraw*` on Linux — add `SUBSYSTEM=="hidraw", ATTRS{idVendor}=="18d1", ATTRS{idProduct}=="800b", MODE="0666"` to `/etc/udev/rules.d/99-open-dlight.rules` for non-root USB access).
- **Windows:** Wi-Fi (`--host`) works with zero extras; for direct USB-C HID install with `uv sync --extra usb` (`hidapi`).

```sh
cd py
uv sync --frozen

# Over USB-C (5V USB power only — works on both stock Google v3.0.4 & open_dlight!):
uv run open-dlight info
uv run open-dlight set --on --bright 65 --temp 40
uv run open-dlight wifi-provision --ssid "YourWiFi"
uv run open-dlight reboot --wait-ip 10

# Wirelessly over Wi-Fi (24V desk power on standalone open_dlight HTTP :3380):
# Open http://dlight.local:3380/ in any phone/desktop browser on your Wi-Fi, or:
uv run open-dlight fx --host dlight.local thinking_warm_breathe
uv run open-dlight roll --host dlight.local --start-kelvin 2600 --end-kelvin 6000 --duration-s 12
uv run open-dlight wait-touch --host dlight.local --timeout 60 --json
uv run open-dlight presence --host dlight.local --enable --phone-ip <android-lan-ip> --auto-off-s 900
uv run open-dlight calendar-watch --host dlight.local --ics-url https://example.com/calendar.ics --json

# Optional: Expose a private HTTPS mobile Web Remote over Tailscale Serve (blocks /api/ota & /api/flash.bin):
uv run open-dlight web-proxy --listen-port 13380 --target-host dlight.local &
tailscale serve --bg 13380
```

### 2. Connect AI Agents via Model Context Protocol (`MCP`)

Add `open-dlight` to Claude Code, Gemini CLI, Google Antigravity, Cursor, or Hermes:

```json
{
  "mcpServers": {
    "open-dlight": {
      "command": "uv",
      "args": [
        "--directory",
        "/path/to/open-dlight/py",
        "run",
        "open-dlight",
        "mcp",
        "--host",
        "<lamp-ip>"
      ]
    }
  }
}
```

Exposes 6 zero-secret tools: `dlight_get_status`, `dlight_set_light`, `dlight_signal_agent_event`, `dlight_roll_spectrum`, `dlight_wait_for_touch`, and `dlight_configure_presence`. See [`integrations/hermes/SKILL.md`](integrations/hermes/SKILL.md).

### 3. Zero-Install Browser WebHID Studio & WebSerial Installer (`web/`)

```sh
cd web
pnpm install --frozen-lockfile
pnpm dev
```

Open in Chrome or Edge (`89+`) to drag live `2600K–6000K` warmth/brightness sliders over WebHID, provision Wi-Fi without SoftAP resets, and capture SHA-256 verified `4 MiB` factory backups.

### 4. Firmware Build, `#![no_std]` Rust Kernel Core & Xtensa `ESP32` QEMU Gate

```sh
# Portable C++20 Pigweed modules & loopback host simulator
./bazelw test //:unit_tests
./bazelw run //:simulator

# #![no_std] Rust pw_kernel-aligned scheduler, 14W thermal guard & waveform engine
(cd rust/dlight_pw_kernel_core && cargo test --locked && cargo clippy --all-targets -- -D warnings)

# Full-system Xtensa ESP32 QEMU emulation + ESP-IDF v5.3.2 Dual-OTA image build (Docker)
./scripts/verify_esp32_qemu.sh
./scripts/build_esp32_idf.sh

# Cable-free wireless OTA upgrade to ota_1 (leaves factory ota_0 untouched!)
(cd py && uv run open-dlight wifi-ota --host <lamp-ip> \
  --firmware ../targets/esp32_ged7/build/open_dlight_ged7.bin --i-accept-ota-risk)
```

---

## Repository Layout

```text
open-dlight/
├── modules/
│   ├── megawin_codec/          # C++20 0x55AA + CRC-16/XMODEM framing & ring decoder
│   ├── lighting_engine/        # C++20 2600K-6000K mixer, 14W cap & 50 Hz waveforms
│   ├── rpc_service/            # Coordinator, Touch/Presence engines, Google Home Local SDK
│   └── test_support/           # Dual Bazel pw_unit_test / standalone ASan+UBSan harness
├── rust/dlight_pw_kernel_core/ # #![no_std] Rust tick scheduler & thermal limiter + C FFI
├── targets/
│   ├── esp32_ged7/             # ESP-IDF v5.3.2 Dual-OTA firmware (LEDC, WTC401, NimBLE, HTTP :3380)
│   └── host_simulator/         # Deterministic host loopback binary
├── proto/dlight/v1/            # Protobuf service & state contracts (pw_rpc)
├── py/                         # Zero-dep Python SDK, CLI, MCP server & calendar watcher (>=95% cov)
├── web/                        # Lit 3 + TypeScript WebHID Studio & esptool-js installer (>=95% cov)
├── scripts/                    # Hermetic ESP-IDF Docker build, Xtensa QEMU gate & artifact analyzers
├── integrations/hermes/        # Agent skill & MCP configuration reference
├── specs/                      # Gherkin BDD contracts for USB, installer safety & MCP firmware
└── docs/
    ├── hardware/               # Verified GED7 GPIO pinout, 4 MiB flash map & teardown safety
    ├── protocol/               # Complete 0x55AA USB HID & 0x0741 JSON tunnel wire spec
    └── adr/                    # Architecture Decision Records (0001..0004)
```

## Documentation & Reverse-Engineering Reference

- **Hardware Pinout & `4 MiB` Flash Partition Table:** [`docs/hardware/ged7_pinout_and_partition_map.md`](docs/hardware/ged7_pinout_and_partition_map.md)
- **Electrical Isolation & Non-Destructive Teardown:** [`docs/hardware/safety_and_teardown.md`](docs/hardware/safety_and_teardown.md)
- **USB HID `0x55AA` + `0x0741` Wire Protocol Spec:** [`docs/protocol/usb_hid_0x55aa.md`](docs/protocol/usb_hid_0x55aa.md)
- **Architecture Decision Records:**
  - [`ADR-0001`](docs/adr/0001-transport-correlation-and-no-blind-replay.md): Correlated Transport & No Blind Replay
  - [`ADR-0002`](docs/adr/0002-dual-mcu-keep-megawin-coprocessor.md): Retain Stock `MG84FL54BD` Coprocessor (`0x40` DFU Block)
  - [`ADR-0003`](docs/adr/0003-mandatory-verified-backup-before-flash.md): Fail-Closed Backup & Dual-OTA Preservation (`ota_0`)
  - [`ADR-0004`](docs/adr/0004-pw-kernel-rust-and-agentic-control.md): `#![no_std]` Rust `pw_kernel` Core & Agentic MCP Surface

## Contributing & License

Contributions are welcome—see [`CONTRIBUTING.md`](CONTRIBUTING.md) and [`SECURITY.md`](SECURITY.md). Licensed under the [Apache License 2.0](LICENSE).

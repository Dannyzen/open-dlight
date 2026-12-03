# `open-dlight`

Open-source **USB HID + LAN SDK**, **Chrome WebHID Studio**, **Pigweed (`pw_system` / `pw_rpc`) ESP32 Firmware**, and **Fail-Closed Repeatable Installer** for the **Google dLight** (`GLAMP001` / `GED7`, FCC ID `2AVY2GED7`).

## Highlights

- **Stock USB HID Unlocked (`0x18d1:0x800b`):** Full two-way support for the reverse-engineered `0x55AA` + `CRC-16/XMODEM` protocol (`0x0701` identity, `0x0710` **off-safe** state updates that don't force the lamp on at night, `0x0711` query, `0x0712` ~2ms touch-slider stream, and `0x0713`/`0x0714` 100-step 16-bit Warm/Cool PWM gamma LUTs).
- **Google-Grade OSS Stack:**
  - **Firmware & RPC (`MODULE.bazel`, `./bazelw`):** Google **Pigweed** (`Bazel 8.9.0`, `bazelisk v1.31.0`, `protobuf 36.2`, `nanopb`), portable zero-heap C++20 modules (`modules/`), and dual-OTA `ESP32` target (`targets/esp32_ged7`).
  - **Python SDK & CLI (`py/`):** Zero mandatory runtime dependencies, strict `mypy` + `ruff`, `>95%` branch/line test coverage (`uv`).
  - **Zero-Install Web Studio & Installer (`web/`):** Google **`lit`** Web Components + Espressif **`esptool-js`** WebSerial bootloader with strict TypeScript/ESLint and `>95%` Vitest coverage (`pnpm`).
- **Fail-Closed Repeatable Installer (`ADR-0003`):** Both CLI and WebSerial installers refuse to erase or write ESP32 flash until a SHA-256 verified `4 MiB` factory image + USB calibration bundle is saved, enabling one-command lossless factory restore and subsequent cable-free **`pw_transfer` wireless OTA**.

> **Electrical Safety:** Leave the `24V` barrel brick **unplugged** when connecting a direct USB-C cable to your computer, or place an `ADuM3160` (`12 Mb/s` Full-Speed) galvanic USB isolator inline. See [`docs/hardware/safety_and_teardown.md`](docs/hardware/safety_and_teardown.md).

## Quickstart

### 1. Control & Stream Your Stock dLight Today (`py/`)
```sh
cd py
uv run open-dlight info
uv run open-dlight state
uv run open-dlight set --on --bright 60 --temp 45
uv run open-dlight lut --table 1
uv run open-dlight monitor
```

### 2. Zero-Install Browser WebHID Studio & WebSerial Installer (`web/`)
```sh
cd web
pnpm install --frozen-lockfile
pnpm dev
```

### 3. Pigweed Bzlmod Build (`./bazelw`)
```sh
./bazelw build //proto/... //modules/... //targets/host_simulator/...
./bazelw test //:unit_tests
./bazelw run //:simulator
```

### 4. Multi-Session Task Tracking (`Beads`)
```sh
bd ready
bd list
```

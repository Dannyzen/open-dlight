# Contributing to `open-dlight`

Thank you for contributing to **`open-dlight`**! Our goal is to maintain a safe, deterministic, zero-cloud firmware and developer SDK for the Google `dLight` (`GED7` / `GLAMP001`) desk lamp.

## 1. Hardware & Safety Invariants

Before testing changes against physical hardware, read [`docs/hardware/safety_and_teardown.md`](docs/hardware/safety_and_teardown.md) and [`SECURITY.md`](SECURITY.md):

1. **`24V` Barrel Brick vs. Direct USB-C:** Disconnect the `24V` barrel power brick whenever connecting an unisolated USB-C cable to a host computer, or use an `ADuM3160` (`12 Mb/s` Full-Speed) galvanic USB isolator.
2. **Never Transmit HID Feature Report `0x40`:** Report ID `0x40` (`[0x40, 0xaa, 0x55, 0x5a, 0xa5, 0x55, 0xaa, 0xa5]`) reboots the `MG84FL54BD` USB bridge into one-way ISP DFU mode (`0x0E6A:0x030B`). Keep the `MG84FL54BD` untouched (`ADR-0002`).
3. **`14W` Thermal Guard (`1,050` Permille):** Never raise `kMaxCombinedPowerPermille` (`1,050`) in `modules/lighting_engine/` or `rust/dlight_pw_kernel_core/`.
4. **Preserve Factory `ota_0` & `factory_nvs`:** All wireless and USB OTA updates stage into `ota_1` (`0x1B0000`) while keeping Google's stock `v3.0.4` firmware in `ota_0` (`0x020000`) and calibration/identity data in `factory_nvs` (`0x340000`) read-only (`ADR-0003`).
5. **Zero Unit Secrets in Git:** Never commit `.bin` flash dumps, `.dlight-backup.tar.gz` bundles, real unit serials (`GL_SN`), `GL_DID`/`GL_PIN` tokens, MAC addresses, or Wi-Fi credentials. Use RFC 5737 documentation IPs (`192.0.2.x`) and synthetic fixtures in tests.

## 2. Development Workflow & Quality Gates

Follow **Red-Green-Refactor TDD**: write a focused failing unit test before changing implementation code, and update [`specs/`](specs/) when modifying user-facing or safety-critical workflows.

Every pull request must pass all four CI suites cleanly:

### Python SDK, CLI & MCP (`py/`)
```sh
cd py
uv sync --frozen
uv run ruff check src tests
uv run ruff format --check src tests
uv run mypy src tests
uv run pytest --cov=open_dlight --cov-report=json:coverage.json --cov-report=term-missing
```
* Enforces strict `mypy` typing and **`>= 95.0%`** branch + statement coverage.

### WebHID Studio & WebSerial Installer (`web/`)
```sh
cd web
pnpm install --frozen-lockfile
pnpm typecheck
pnpm lint
pnpm test:coverage
pnpm build
```
* Enforces strict `tsc --noEmit`, ESLint, and **`>= 95.0%`** statement/line/function coverage (`>= 90.0%` branches).

### `#![no_std]` Rust `pw_kernel` Core (`rust/dlight_pw_kernel_core/`)
```sh
cd rust/dlight_pw_kernel_core
cargo fmt --check
cargo clippy --all-targets -- -D warnings
cargo test --locked
```

### C++20 Pigweed Modules, Host Simulator & Xtensa `ESP32` QEMU
```sh
./bazelw test //:unit_tests
./bazelw run //:simulator
./scripts/verify_esp32_qemu.sh
./scripts/build_esp32_idf.sh
```
* `verify_esp32_qemu.sh` boots `open_dlight_ged7` inside `qemu-system-xtensa -machine esp32` and verifies `/api/info`, `/api/state`, `50 Hz` waveforms, `/api/touch`, `/api/presence`, Google Home Local SDK `TCP :3333`, `/api/ota`, and byte-exact `4 MiB` SPI flash readback.

## 3. License

By contributing to `open-dlight`, you agree that your contributions will be licensed under the [Apache License, Version 2.0](LICENSE).

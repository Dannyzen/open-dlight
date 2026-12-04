# Project Instructions for AI Agents

Read [`AGENTS.md`](AGENTS.md) for the complete architecture map, cross-platform rules (Linux, macOS, Windows), hardware safety invariants (`0x40` DFU block, `24V` USB isolation, `1,050`-permille `14W` cap, Dual-OTA `ota_0` preservation), and verification gates.

## Quick Verification Commands

```sh
# Python SDK + MCP + Calendar Watcher (>=95% coverage across Linux, macOS, Windows)
(cd py && uv run ruff check src tests && uv run mypy src tests && uv run pytest --cov=open_dlight)

# WebHID Studio + WebSerial Installer (>=95% coverage)
(cd web && pnpm typecheck && pnpm lint && pnpm test:coverage && pnpm build)

# #![no_std] Rust pw_kernel Core
(cd rust/dlight_pw_kernel_core && cargo fmt --check && cargo clippy --all-targets -- -D warnings && cargo test --locked)

# C++20 Pigweed Modules + Xtensa ESP32 QEMU + ESP-IDF Firmware
./bazelw test //:unit_tests && ./scripts/verify_esp32_qemu.sh && ./scripts/build_esp32_idf.sh
```

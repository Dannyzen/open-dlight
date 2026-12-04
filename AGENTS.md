# `open-dlight` — AI Coding Agent Guide

Canonical engineering, safety, and verification guide for AI coding agents working on **`open-dlight`** (open-source Google Pigweed + `#![no_std]` Rust firmware, Python SDK/CLI/MCP server, and Lit/WebHID/WebSerial Studio for the **Google `dLight`**, `Model GED7` / `GLAMP001`, FCC ID `2AVY2GED7`, USB `0x18d1:0x800b`).

---

## 1. Repository Architecture

| Path | Stack | Responsibility |
| :--- | :--- | :--- |
| `modules/megawin_codec/` | C++20 (`pw_cc_library`) | Zero-heap `0x55AA` + `CRC-16/XMODEM` framing & streaming ring-buffer decoder for the `MG84FL54BD` coprocessor |
| `modules/lighting_engine/` | C++20 (`pw_cc_library`) | `2600K–6000K` tunable-white mixer, `1,050`-permille `14W` thermal limiter, off-safe state staging, and `50 Hz` temporal waveform synthesizer |
| `modules/rpc_service/` | C++20 (`pw_cc_library`) | `DLightCoordinator`, `OtaRollbackGuard` (`60s`), `TouchGestureTracker`, `PresenceAutoWakeEngine`, and Google Home Local SDK (`_ged7._tcp` mDNS, UDP `:9478`, TCP `:3333`) |
| `rust/dlight_pw_kernel_core/` | `#![no_std]` Rust (`1.81+`) | `#[forbid(unsafe_code)]` core priority/deadline tick scheduler, `14W` thermal guard, and waveform engine modeled on `@pigweed//pw_kernel` (`#[repr(C)]` FFI in `include/`) |
| `targets/esp32_ged7/` | ESP-IDF `v5.3.2` + C++20 | Physical `GED7` Dual-OTA firmware (`20 kHz` `10-bit` `LEDC` `GPIO 32/33/15`, `UART1` `GPIO 18/5`, `WTC401` SPI touch, `GPIO 13` 3s pinhole rollback, NimBLE + LAN presence, HTTP `:3380`, wireless `/api/ota`) |
| `targets/host_simulator/` | C++20 | Deterministic macOS/Linux loopback simulator (`//:simulator`) |
| `py/` | Python `3.11+` (`uv`, zero deps) | `open-dlight` CLI, USB HID + LAN SDK, JSON-RPC 2.0 `mcp` server, `calendar-watch` `.ics`/JSON alerting, and fail-closed `4 MiB` backup/OTA installer |
| `web/` | TypeScript, Lit `3`, `esptool-js` | Zero-install Chrome WebHID controller (`0x55AA` + `0x0741` Wi-Fi provisioning) and WebSerial backup/restore Studio (`pnpm`, Vite, Vitest) |
| `docs/` & `specs/` | Markdown & Gherkin | Hardware pinout/partition map, USB `0x55AA` wire specification, ADRs (`0001`–`0004`), and executable BDD behavior specs |

---

## 2. Mandatory Hardware & Security Invariants

1. **Never send HID Feature Report `0x40`:** Report ID `0x40` (`[0x40, 0xaa, 0x55, 0x5a, 0xa5, 0x55, 0xaa, 0xa5]`) reboots the `MG84FL54BD` bridge into one-way ISP DFU mode (`0x0e6a:0x0050`). Leave `MG84FL54BD` stock (`ADR-0002`).
2. **`24V` Barrel Brick vs. Direct USB-C:** Never instruct users to connect direct unisolated USB-C while `24V` barrel power is plugged in (`ADR-0003`; see `docs/hardware/safety_and_teardown.md`). Use wireless HTTP `:3380` / `open-dlight wifi-ota` whenever running on `24V`.
3. **`14W` Thermal Ceiling:** Combined `warm_permille + cool_permille` must never exceed `1,050` permille (`10-bit` `LEDC <= 1023`).
4. **Dual-OTA Safety:** Keep stock Google `v3.0.4` untouched in `ota_0` (`0x020000`) and `factory_nvs` (`0x340000` `google_cfg`) read-only; stage custom firmware into inactive `ota_1` (`0x1B0000`).
5. **Zero Unit Secrets in Source:** Never commit `.bin` dumps, `.dlight-backup.tar.gz` bundles, real serial numbers (`GL_SN`), `GL_DID`/`GL_PIN` tokens, real MACs, local machine paths, or Wi-Fi credentials.

---

## 3. Build, Lint & Test Gates

Run the relevant gates and observe exit code `0` before claiming verification:

```sh
# 1. Python SDK, CLI & MCP Server (strict mypy + ruff + >=95% coverage)
cd py
uv sync --frozen
uv run ruff check src tests
uv run ruff format --check src tests
uv run mypy src tests
uv run pytest --cov=open_dlight --cov-report=json:coverage.json --cov-report=term-missing

# 2. WebHID Studio & WebSerial Installer (strict tsc + eslint + >=95% coverage)
cd ../web
pnpm install --frozen-lockfile
pnpm typecheck
pnpm lint
pnpm test:coverage
pnpm build

# 3. #![no_std] Rust pw_kernel Core
cd ../rust/dlight_pw_kernel_core
cargo fmt --check
cargo clippy --all-targets -- -D warnings
cargo test --locked

# 4. C++20 Pigweed Portable Modules, Host Simulator & ESP32 QEMU + ESP-IDF
cd ../..
./bazelw test //:unit_tests
./bazelw run //:simulator
./scripts/verify_esp32_qemu.sh
./scripts/build_esp32_idf.sh
```

## 4. Non-Interactive Shell Commands

Always pass non-interactive flags (`cp -f`, `mv -f`, `rm -f`, `HOMEBREW_NO_AUTO_UPDATE=1`) so automated workflows never block on tty prompts.

<!-- BEGIN BEADS INTEGRATION v:1 profile:minimal hash:1105d646 -->
## Beads Issue Tracker

This project uses **bd (beads)** for issue tracking. Run `bd prime` to see full workflow context and commands.

### Quick Reference

```bash
bd ready              # Find available work
bd show <id>          # View issue details
bd update <id> --claim  # Claim work
bd close <id>         # Complete work
```

### Rules

- Use `bd` for ALL task tracking — do NOT use TodoWrite, TaskCreate, or markdown TODO lists
- Run `bd prime` for detailed command reference and session close protocol
- Use `bd remember` for persistent knowledge — do NOT use MEMORY.md files

**Architecture in one line:** issues live in a local Dolt DB; sync uses `refs/dolt/data` on your git remote; `.beads/issues.jsonl` is a passive export. See https://github.com/gastownhall/beads/blob/main/docs/core-concepts/sync-concepts.md for details and anti-patterns.

## Agent Context Profiles

The managed Beads block is task-tracking guidance, not permission to override repository, user, or orchestrator instructions.

- **Conservative (default)**: Use `bd` for task tracking. Do not run git commits, git pushes, or Dolt remote sync unless explicitly asked. At handoff, report changed files, validation, and suggested next commands.
- **Minimal**: Keep tool instruction files as pointers to `bd prime`; use the same conservative git policy unless active instructions say otherwise.
- **Team-maintainer**: Only when the repository explicitly opts in, agents may close beads, run quality gates, commit, and push as part of session close. A current "do not commit" or "do not push" instruction still wins.

## Session Completion

This protocol applies when ending a Beads implementation workflow. It is subordinate to explicit user, repository, and orchestrator instructions.

1. **File issues for remaining work** - Create beads for anything that needs follow-up
2. **Run quality gates** (if code changed) - Tests, linters, builds
3. **Update issue status** - Close finished work, update in-progress items
4. **Handle git/sync by active profile**:
   ```bash
   # Conservative/minimal/default: report status and proposed commands; wait for approval.
   git status

   # Team-maintainer opt-in only, unless current instructions forbid it:
   git pull --rebase
   git push
   git status
   ```
5. **Hand off** - Summarize changes, validation, issue status, and any blocked sync/commit/push step

**Critical rules:**
- Explicit user or orchestrator instructions override this Beads block.
- Do not commit or push without clear authority from the active profile or the current user request.
- If a required sync or push is blocked, stop and report the exact command and error.
<!-- END BEADS INTEGRATION -->

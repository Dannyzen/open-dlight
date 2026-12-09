# `open-dlight` — Python SDK, CLI, MCP Server & Calendar Watcher

Zero-dependency Python `3.11+` package for driving both stock (`v3.0.4`) and standalone Pigweed (`open_dlight_ged7`) **Google `dLight`** (`Model GED7` / `GLAMP001`) desk lamps over USB HID (`0x18d1:0x800b`) and Wi-Fi (`HTTP :3380` / `TCP :3333`).

## Subcommands

```sh
uv run open-dlight info [--host IP] [--json]      # Query hardware identity (redacts pairing tokens)
uv run open-dlight state [--host IP] [--json]     # Read current power, brightness & color temp
uv run open-dlight set [--on|--off] [--bright N] [--temp N]
uv run open-dlight fx <preset> [--host IP]        # Trigger 50 Hz temporal agent waveforms
uv run open-dlight roll [--host IP] --start-kelvin 2600 --end-kelvin 6000 --duration 10
uv run open-dlight wait-touch [--host IP]         # Physical Tap-to-Approve human-in-the-loop gate
uv run open-dlight presence --host <ip> --enable --phone-ip <android-ip>
uv run open-dlight calendar-watch [--host IP] --ics-url <https-ics-url>
uv run open-dlight mcp [--host IP]                # Start JSON-RPC 2.0 stdio MCP server (6 tools)
uv run open-dlight wifi-provision --ssid <ssid>   # Provision Wi-Fi over USB 0x0741 (zero SoftAP)
uv run open-dlight wifi-ota --host <ip> --firmware <bin> --i-accept-ota-risk
uv run open-dlight wifi-backup --host <ip> --output <bundle.dlight-backup.tar.gz>
uv run open-dlight verify-backup <bundle.dlight-backup.tar.gz>
```

## Development & Quality Gates

```sh
uv sync --frozen
uv run ruff check src tests
uv run ruff format --check src tests
uv run mypy src tests
uv run pytest --cov=open_dlight --cov-report=json:coverage.json --cov-report=term-missing
```

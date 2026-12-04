---
name: open-dlight
description: "Control the Google dLight (GED7 / GLAMP001) desk lamp via MCP or CLI over standalone Pigweed HTTP :3380 or USB HID 0x55AA (off-safe staging, 2600K-6000K tunable white, and semantic agent light cues)."
---

# `open-dlight` Agent Integration & MCP Server

Physical `GED7` hardware uses a `14W`, high-CRI (`>90`) **dual-channel Tunable White** array (`2600K` Warm Amber-White on `GPIO 33` + `6000K` Crisp Daylight Cool-White on `GPIO 32`). `open-dlight` turns that continuous `2600K–6000K` spectrum plus `50 Hz` temporal waveforms into an unmistakable, zero-glare ambient status peripheral for AI agents.

## 1. Model Context Protocol (`MCP`) Server Configuration

Add `open-dlight mcp` to Antigravity, Gemini CLI, Claude Desktop, Cursor, or Hermes (`mcpServers`):

```json
{
  "mcpServers": {
    "open-dlight": {
      "command": "uv",
      "args": [
        "--directory",
        "/Users/danny/projects/open-dlight/py",
        "run",
        "open-dlight",
        "mcp"
      ]
    }
  }
}
```

> When running standalone Pigweed firmware (`open_dlight_ged7` on `ota_1`) wirelessly without USB-C attached, append `"--host", "<lamp-lan-ip>"` to `"args"` for native on-device `20 kHz` `LEDC` hardware waveforms!

### Exposed MCP Tools
- `dlight_get_status` — Reads power, brightness (`0..100%`), Kelvin (`2600..6000K`), and active waveform (secrets redacted).
- `dlight_set_light` — Off-safe control of `on`, `brightness_pct` (`0..100`), and `kelvin` (`2600..6000`).
- `dlight_roll_spectrum` — Smoothly crossfades (`pendulum=true` `start -> end -> start` or one-way `start -> end`) across any `2600K..6000K` color-temperature and brightness curve over `duration_s` and `cycles`.
- `dlight_signal_agent_event` — Triggers semantic agent cues:
  - `thinking_warm_breathe` (`2900K` calm study pulse while researching/building)
  - `needs_approval_amber_pulse` (`2600K` warm two-tap when blocked on human approval)
  - `task_complete_cool_chime` (`6000K` crisp daylight double-chime, then restores prior state)
  - `ci_failed_alert` (`2600K` rapid high-contrast alert, then restores prior state)
  - `focus_daylight_5200k` (`5200K` @ `85%` steady coding light)
  - `wind_down_2700k` (`5600K -> 2700K` circadian ramp)
  - `candle_idle` (`2600K` deterministic warm ember shimmer)

## 2. Direct CLI Commands

Run from `/Users/danny/projects/open-dlight/py`:

```sh
# Query identity & current state over USB HID (works on stock v3.0.4 + standalone Pigweed):
uv run open-dlight info --json
uv run open-dlight state --json

# Off-safe circadian pre-staging (updates warmth/brightness WITHOUT turning lamp on!):
uv run open-dlight set --bright 25 --temp 85

# Trigger semantic agent light cues (USB HID or --host <ip> for standalone Pigweed :3380):
uv run open-dlight fx task_complete_cool_chime --json
uv run open-dlight fx needs_approval_amber_pulse --json
```

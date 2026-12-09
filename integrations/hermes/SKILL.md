---
name: open-dlight
description: "Control the Google dLight (GED7 / GLAMP001) desk lamp via MCP or CLI over standalone Pigweed HTTP :3380 or USB HID 0x55AA: off-safe staging, 2600K-6000K spectrum rolls, physical Tap-to-Approve, BLE/Android sit-to-wake presence, and 5-minute calendar meeting warnings."
---

# `open-dlight` Agent Integration & MCP Server

Physical `GED7` hardware uses a `14W`, high-CRI (`>90`) **dual-channel Tunable White** array (`2600K` Warm Amber-White on `GPIO 33` + `6000K` Crisp Daylight Cool-White on `GPIO 32`). `open-dlight` turns that continuous `2600K–6000K` spectrum, capacitive touch bar, and `50 Hz` temporal waveform engine into an ambient physical peripheral for AI agents.

## 1. Model Context Protocol (`MCP`) Server Configuration

Add `open-dlight mcp` to Antigravity, Gemini CLI, Claude Code, Cursor, or Hermes (`mcpServers`):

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
        "<lamp-lan-ip>"
      ]
    }
  }
}
```

> Omit `"--host", "<lamp-lan-ip>"` when driving the lamp directly over `5V` USB-C HID (`0x18d1:0x800b`).

### Exposed MCP Tools
- `dlight_get_status` — Reads power, brightness (`0..100%`), Kelvin (`2600..6000K`), and active waveform (secrets redacted).
- `dlight_set_light` — Off-safe control of `on`, `brightness_pct` (`0..100`), and `kelvin` (`2600..6000`).
- `dlight_roll_spectrum` — Smoothly crossfades (`pendulum=true` `start -> end -> start` or one-way `start -> end`) across any `2600K..6000K` color-temperature and brightness curve over `duration_s` and `cycles`.
- `dlight_wait_for_touch` — **Physical "Tap-to-Approve" button:** pulses `2600K` amber until the user physically taps the lamp's power pad / swipes up (`"approved"`, plays `6000K` chime) or swipes brightness down (`<= 20%`, `"rejected"`), then restores the prior lighting state.
- `dlight_configure_presence` — Configures autonomous **NimBLE passive BLE RSSI + zero-app Android Wi-Fi IP (`phone_ip`)** sit-to-wake (`Sunrise` wake + idle auto-off while respecting manual power-off).
- `dlight_signal_agent_event` — Triggers semantic agent cues:
  - `thinking_warm_breathe` (`2900K` calm study pulse while researching/building)
  - `needs_approval_amber_pulse` (`2600K` warm two-tap when blocked on human approval)
  - `task_complete_cool_chime` (`6000K` crisp daylight double-chime, then restores prior state)
  - `ci_failed_alert` (`2600K` rapid high-contrast alert, then restores prior state)
  - `meeting_warning_5m` (`4800K` gentle 3-breath 5-minute meeting heads-up, then restores prior state)
  - `focus_daylight_5200k` (`5200K` @ `85%` steady coding light)
  - `wind_down_2700k` (`5600K -> 2700K` circadian ramp)
  - `candle_idle` (`2600K` deterministic warm ember shimmer)

## 2. Direct CLI Commands

Run from `<repo-root>/py`:

```sh
# Query identity & current state (USB HID by default, or --host <lamp-lan-ip> over HTTP :3380):
uv run open-dlight info --host <lamp-lan-ip> --json
uv run open-dlight state --host <lamp-lan-ip> --json

# Smooth Kelvin spectrum roll & physical Tap-to-Approve gate:
uv run open-dlight roll --host <lamp-lan-ip> --start-kelvin 2600 --end-kelvin 6000 --duration 10 --json
uv run open-dlight wait-touch --host <lamp-lan-ip> --timeout 60 --json

# Enable zero-app Android Wi-Fi + BLE sit-to-wake presence:
uv run open-dlight presence --host <lamp-lan-ip> --enable --phone-ip <android-lan-ip> --auto-off-s 900

# Trigger a deduplicated 5-minute calendar meeting warning from .ics or Graph/GCal JSON:
uv run open-dlight calendar-watch --host <lamp-lan-ip> --ics-url https://example.com/calendar.ics --json
```

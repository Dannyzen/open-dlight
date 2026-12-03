---
name: open-dlight
description: "Control the Google dLight desk lamp over USB HID (off-safe circadian staging, brightness, warmth, live touch telemetry)."
---

# `open-dlight` Agent Skill

Run from `/Users/danny/projects/open-dlight/py`:

```sh
uv run open-dlight info --json
uv run open-dlight state --json
uv run open-dlight set --on --bright 75 --temp 50
# Off-safe circadian pre-staging (updates warmth/brightness WITHOUT turning lamp on!):
uv run open-dlight set --bright 20 --temp 10
```

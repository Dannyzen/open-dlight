#!/usr/bin/env -S uv run --script
# /// script
# requires-python = ">=3.11"
# dependencies = []
# ///
"""Deterministic 16-bit Warm/Cool PWM LUT thermal & LEDC compare analyzer."""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "py" / "src"))

from open_dlight.artifact_intel import inspect_pwm_luts_artifact


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description=(
            "Deterministically analyze Google dLight 100-step 16-bit Warm/Cool PWM LUTs "
            "from factory_usb_luts.json or a .dlight-backup.tar.gz bundle."
        )
    )
    parser.add_argument("lut_artifact", type=Path, help="Path to LUT JSON or .dlight-backup.tar.gz")
    parser.add_argument("--json", action="store_true", help="Emit machine-readable JSON")
    args = parser.parse_args(argv)

    try:
        report = inspect_pwm_luts_artifact(args.lut_artifact)
    except (FileNotFoundError, ValueError, OSError) as exc:
        print(f"Error: {exc}", file=sys.stderr)
        return 1
    if args.json:
        print(json.dumps(report, indent=2, sort_keys=True))
        return 0

    print(f"# Google dLight PWM LUT Calibration Report ({args.lut_artifact.name})\n")
    print("```json")
    print(json.dumps(report, indent=2, sort_keys=True))
    print("```")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

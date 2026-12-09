#!/usr/bin/env -S uv run --script
# /// script
# requires-python = ">=3.11"
# dependencies = []
# ///
"""Deterministic Megawin MG84FL54BD v1.41 DevKit analyzer (EasyPOD_UART & 0x40 DFU proof)."""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "py" / "src"))

from open_dlight.artifact_intel import inspect_megawin_devkit_artifact


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description=(
            "Deterministically verify Megawin MG84FL54BD EasyPOD_UART descriptors, 576B XRAM, "
            "SBUF busy-poll FIFO pacing, and Feature Report 0x40 DFU hazard from DevKit v1.41."
        )
    )
    parser.add_argument(
        "devkit_path",
        type=Path,
        help="Path to MG84FL54BD_DevKit_v1.41.bin (ZIP) or unpacked DevKit directory",
    )
    parser.add_argument("--json", action="store_true", help="Emit machine-readable JSON")
    args = parser.parse_args(argv)

    try:
        report = inspect_megawin_devkit_artifact(args.devkit_path)
    except (FileNotFoundError, ValueError, OSError) as exc:
        print(f"Error: {exc}", file=sys.stderr)
        return 1
    if args.json:
        print(json.dumps(report, indent=2, sort_keys=True))
        return 0

    print(f"# Megawin MG84FL54BD DevKit Report ({args.devkit_path.name})\n")
    print("```json")
    print(json.dumps(report, indent=2, sort_keys=True))
    print("```")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

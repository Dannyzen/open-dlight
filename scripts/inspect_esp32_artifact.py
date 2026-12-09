#!/usr/bin/env -S uv run --script
# /// script
# requires-python = ">=3.11"
# dependencies = []
# ///
"""Deterministic ESP32 flash/OTA artifact analyzer (partition map, OEM files, Xtensa GPIOs)."""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "py" / "src"))

from open_dlight.artifact_intel import inspect_esp32_dump_artifact


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description=(
            "Deterministically extract partition layout, esp_app_desc_t headers, OEM source "
            "paths, and Xtensa-decoded GED7 GPIO/peripheral pins from a .dlight-backup.tar.gz "
            "or raw ESP32 .bin image (never reads or emits NVS/cert secrets)."
        )
    )
    parser.add_argument("artifact", type=Path, help="Path to .dlight-backup.tar.gz or .bin")
    parser.add_argument("--json", action="store_true", help="Emit machine-readable JSON")
    args = parser.parse_args(argv)

    try:
        report = inspect_esp32_dump_artifact(args.artifact)
    except (FileNotFoundError, ValueError, OSError) as exc:
        print(f"Error: {exc}", file=sys.stderr)
        return 1
    if args.json:
        print(json.dumps(report, indent=2, sort_keys=True))
        return 0

    print(f"# ESP32 Artifact Report ({args.artifact.name}, {report['input_size_bytes']} bytes)\n")
    print("## 1. Partition Table")
    for p in report["partitions"]:
        print(
            f"- `{p['label']:12s}` type=`{p['type']}` sub=`{p['subtype']}` "
            f"offset=`{p['offset_hex']}` size=`{p['size_bytes']}` B"
        )
    print("\n## 2. Application Slots (`esp_app_desc_t`)")
    for app in report["apps"]:
        slot = app.get("partition", "standalone")
        print(
            f"- `{slot}`: `{app['project_name']}` version=`{app['version']}` "
            f"idf=`{app['idf_ver']}` built=`{app['compile_date']} {app['compile_time']}`"
        )
    print("\n## 3. Xtensa Machine-Code Decoded GED7 Hardware Profile")
    print("```json")
    print(json.dumps(report["ged7_hardware_profile"], indent=2, sort_keys=True))
    print("```")
    print(f"\n## 4. OEM Non-IDF Source Paths ({len(report['oem_source_files'])})")
    for src in report["oem_source_files"]:
        print(f"- `{src}`")
    print("\n## 5. Verified Protocol & NVS Namespace Tokens")
    print("- " + ", ".join(f"`{t}`" for t in report["protocol_tokens"]))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

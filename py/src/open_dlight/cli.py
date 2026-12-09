"""Command-line interface for open-dlight (`info`, `state`, `set`, `lut`, `monitor`)."""

from __future__ import annotations

import argparse
import getpass
import json
import signal
import sys
import time
from datetime import datetime
from pathlib import Path

from ._cross_platform_hid import create_default_hid_backend
from .artifact_intel import inspect_esp32_dump_artifact
from .calendar_alert import (
    CalendarEvent,
    check_and_alert_upcoming_meetings,
    fetch_ics_url,
    parse_ics_events,
    parse_json_events,
)
from .codec import (
    OPCODE_ACK,
    OPCODE_EVENT_STATE,
    OPCODE_GET_STATE,
    OPCODE_JSON_OR_LOG,
    DLightFrame,
    decode_usb_json_or_log,
)
from .installer import (
    BackupBundle,
    UsbOtaServer,
    capture_wifi_backup_and_confirm,
    extract_factory_device_id,
    push_wifi_ota_http,
    push_wifi_ota_tcp3333,
)
from .mcp_server import (
    AGENT_SIGNAL_PRESETS,
    AgentLampDriver,
    McpStdioServer,
    StandaloneHttpLampDriver,
    UsbHidLampDriver,
)
from .tcp_lan import DLightLanClient
from .usb_hid import DLightUsbClient, HIDBackend
from .web_proxy import LampReverseProxyConfig, create_lamp_proxy_server


def _bar(value: int, width: int = 16) -> str:
    clamped = max(0, min(100, value))
    filled = round((clamped / 100) * width)
    return "█" * filled + "░" * (width - filled)


def format_frame_line(frame: DLightFrame, *, use_color: bool) -> str:
    ts = datetime.now().strftime("%H:%M:%S.%f")[:-3]
    crc_tag = "OK" if frame.crc_valid else f"BAD(exp=0x{frame.crc_computed:04x})"
    crc_str = (
        (f"\033[32mCRC:{crc_tag}\033[0m" if frame.crc_valid else f"\033[31;1mCRC:{crc_tag}\033[0m")
        if use_color
        else f"CRC:{crc_tag}"
    )

    if (
        frame.opcode in (OPCODE_GET_STATE, OPCODE_EVENT_STATE)
        and frame.power is not None
        and frame.brightness is not None
        and frame.color_temp_raw is not None
    ):
        kind = "STATE" if frame.opcode == OPCODE_GET_STATE else "TOUCH"
        pwr_str = (
            ("\033[42;30;1m  ON  \033[0m" if frame.power else "\033[100;37m OFF  \033[0m")
            if use_color
            else ("[ ON  ]" if frame.power else "[ OFF ]")
        )
        bri_bar = (
            f"\033[33m{_bar(frame.brightness)}\033[0m" if use_color else _bar(frame.brightness)
        )
        tmp_bar = (
            f"\033[36m{_bar(frame.color_temp_raw)}\033[0m"
            if use_color
            else _bar(frame.color_temp_raw)
        )
        return (
            f"[{ts}] {kind:5s} {pwr_str}  "
            f"Bright [{bri_bar}] {frame.brightness:3d}%  "
            f"Temp [{tmp_bar}] {frame.color_temp_raw:3d}/100  "
            f"seq=0x{frame.seq:02x} {crc_str}"
        )

    if frame.opcode == OPCODE_ACK:
        return f"[{ts}] ACK   seq=0x{frame.seq:02x} {crc_str}"

    if frame.opcode == OPCODE_JSON_OR_LOG:
        try:
            body = decode_usb_json_or_log(frame.payload)
        except ValueError:
            body = frame.payload.hex()
        return f"[{ts}] ESP32 {body}  seq=0x{frame.seq:02x} {crc_str}"

    return (
        f"[{ts}] opcode=0x{frame.opcode:04x} len={len(frame.payload)}B "
        f"seq=0x{frame.seq:02x} {crc_str}"
    )


def format_frame_json(frame: DLightFrame) -> str:
    return json.dumps(
        {
            "ts": time.time(),
            "opcode": f"0x{frame.opcode:04x}",
            "power": frame.power,
            "brightness_pct": frame.brightness,
            "color_temp_raw": frame.color_temp_raw,
            "seq": frame.seq,
            "crc_valid": frame.crc_valid,
            "raw_hex": frame.raw.hex(),
        },
        separators=(",", ":"),
    )


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="open-dlight",
        description="Open USB HID + Pigweed firmware toolkit for Google dLight (GED7).",
    )
    sub = parser.add_subparsers(dest="subcmd")

    p_info = sub.add_parser(
        "info", help="Query lamp identity over USB 0x0701 or standalone HTTP :3380 (--host)."
    )
    p_info.add_argument("--host", default=None, help="Standalone Pigweed lamp IP (default: USB).")
    p_info.add_argument("--port", type=int, default=3380)
    p_info.add_argument("--json", action="store_true")

    p_state = sub.add_parser(
        "state", help="Query current lamp state over USB 0x0711 or standalone HTTP :3380 (--host)."
    )
    p_state.add_argument("--host", default=None, help="Standalone Pigweed lamp IP (default: USB).")
    p_state.add_argument("--port", type=int, default=3380)
    p_state.add_argument("--json", action="store_true")

    p_set = sub.add_parser("set", help="Set power, brightness, and/or warmth (off-safe).")
    pwr = p_set.add_mutually_exclusive_group()
    pwr.add_argument("--on", action="store_true")
    pwr.add_argument("--off", action="store_true")
    p_set.add_argument("--bright", type=int, default=None, metavar="0..100")
    p_set.add_argument("--temp", type=int, default=None, metavar="0..100")
    p_set.add_argument("--json", action="store_true")

    p_lut = sub.add_parser("lut", help="Read 0x0714 100-step 16-bit PWM LUT over USB.")
    p_lut.add_argument("--table", type=int, default=1)
    p_lut.add_argument("--json", action="store_true")

    p_mon = sub.add_parser("monitor", help="Stream live touch & state telemetry.")
    p_mon.add_argument("--duration", type=float, default=None)
    p_mon.add_argument("--raw-chunks", action="store_true")
    p_mon.add_argument("--json", action="store_true")

    p_dump = sub.add_parser(
        "analyze-dump", help="Inspect ESP32 partition table & app metadata in a 4 MiB dump."
    )
    p_dump.add_argument("image", type=Path)
    p_dump.add_argument("--json", action="store_true")

    p_ver = sub.add_parser(
        "verify-backup", help="Verify SHA-256 and manifest integrity of a .dlight-backup.tar.gz."
    )
    p_ver.add_argument("bundle", type=Path)
    p_ver.add_argument("--json", action="store_true")

    p_ujson = sub.add_parser(
        "usb-json", help="Tunnel a read-only JSON query directly to the ESP32 over USB 0x0741."
    )
    p_ujson.add_argument(
        "--type",
        default="QUERY_DEVICE_INFO",
        choices=["QUERY_DEVICE_INFO", "QUERY_DEVICE_STATES"],
    )

    p_wifi = sub.add_parser(
        "wifi-provision", help="Provision Wi-Fi over USB 0x0741 without SoftAP factory reset."
    )
    p_wifi.add_argument("--ssid", required=True)
    p_wifi.add_argument(
        "--password-stdin",
        action="store_true",
        help="Read Wi-Fi password from stdin instead of interactive prompt.",
    )

    p_reb = sub.add_parser(
        "reboot", help="Reboot internal ESP32 over USB 0x0752 and optionally capture LAN IP."
    )
    p_reb.add_argument("--wait-ip", type=float, default=0.0, metavar="SECONDS")
    p_reb.add_argument("--json", action="store_true")

    p_probe = sub.add_parser(
        "usb-ota-probe",
        help="Run a read-only HTTP 404 reachability check via USB 0x0741 UPDATE (0 bytes written).",
    )
    p_probe.add_argument("--advertise-host", required=True)
    p_probe.add_argument("--wait-s", type=float, default=6.0)

    p_uota = sub.add_parser(
        "usb-ota",
        help="Serve an 0xE9 ESP-IDF app image to inactive ota_1 via USB 0x0741 UPDATE.",
    )
    p_uota.add_argument("--firmware", type=Path, required=True)
    p_uota.add_argument("--advertise-host", required=True)
    p_uota.add_argument("--wait-s", type=float, default=15.0)
    p_uota.add_argument(
        "--i-accept-ota-risk",
        action="store_true",
        help="Explicitly authorize serving the OTA image into inactive ota_1.",
    )

    p_wbak = sub.add_parser(
        "wifi-backup",
        help="Download 4 MiB flash from open-dlight ota_1 over Wi-Fi, then confirm or rollback.",
    )
    p_wbak.add_argument("--host", required=True)
    p_wbak.add_argument("--port", type=int, default=3380)
    p_wbak.add_argument("--output", type=Path, required=True)
    p_wbak.add_argument(
        "--rollback-after-backup",
        action="store_true",
        help="Immediately POST /api/rollback after SHA-256 verification to return to stock ota_0.",
    )

    p_linfo = sub.add_parser(
        "lan-info",
        help="Query TCP :3333 QUERY_DEVICE_INFO + QUERY_DEVICE_STATES over LAN.",
    )
    p_linfo.add_argument("--host", required=True)
    p_linfo.add_argument("--port", type=int, default=3333)
    p_linfo.add_argument("--device-id", default=None, help="Factory GL_DID (avoids USB lookup).")
    p_linfo.add_argument(
        "--backup-bundle", type=Path, default=None, help="Extract GL_DID from backup bundle."
    )

    p_fx = sub.add_parser(
        "fx",
        help="Trigger a semantic Tunable-White agent effect over standalone HTTP :3380 or USB.",
    )
    p_fx.add_argument("event", choices=list(AGENT_SIGNAL_PRESETS.keys()))
    p_fx.add_argument("--host", default=None, help="Standalone Pigweed lamp IP (default: USB HID).")
    p_fx.add_argument("--port", type=int, default=3380)
    p_fx.add_argument("--cycles", type=int, default=None)
    p_fx.add_argument("--step-delay", type=float, default=0.09)
    p_fx.add_argument("--json", action="store_true")

    p_mcp = sub.add_parser(
        "mcp",
        help="Run the Model Context Protocol (MCP) JSON-RPC 2.0 server over stdio for AI agents.",
    )
    p_mcp.add_argument(
        "--host", default=None, help="Standalone Pigweed lamp IP (default: USB HID)."
    )
    p_mcp.add_argument("--port", type=int, default=3380)

    p_roll = sub.add_parser(
        "roll",
        help="Smoothly crossfade ('roll') between two color temperatures (2600K..6000K).",
    )
    p_roll.add_argument("--host", default=None, help="Standalone Pigweed lamp IP.")
    p_roll.add_argument("--port", type=int, default=3380)
    p_roll.add_argument("--start-kelvin", type=int, default=2600)
    p_roll.add_argument("--end-kelvin", type=int, default=6000)
    p_roll.add_argument("--start-bright", type=int, default=65)
    p_roll.add_argument("--end-bright", type=int, default=90)
    p_roll.add_argument("--duration", type=float, default=6.0)
    p_roll.add_argument("--cycles", type=int, default=1)
    p_roll.add_argument("--one-way", action="store_true", help="Glide start->end without return.")
    p_roll.add_argument("--steps", type=int, default=None)
    p_roll.add_argument("--json", action="store_true")

    p_wota = sub.add_parser(
        "wifi-ota",
        help="Push a firmware image wirelessly over Wi-Fi (HTTP :3380 /api/ota or TCP :3333).",
    )
    p_wota.add_argument("--host", required=True)
    p_wota.add_argument("--port", type=int, default=None)
    p_wota.add_argument("--firmware", type=Path, required=True)
    p_wota.add_argument(
        "--via-tcp-3333",
        action="store_true",
        help="Use TCP :3333 UPDATE pull flow (preserves stock ota_0 when booting from ota_0).",
    )
    p_wota.add_argument("--advertise-host", default=None)
    p_wota.add_argument("--backup-bundle", type=Path, default=None)
    p_wota.add_argument("--wait-s", type=float, default=15.0)
    p_wota.add_argument("--allow-overwrite-ota0", action="store_true")
    p_wota.add_argument("--i-accept-ota-risk", action="store_true")

    p_wt = sub.add_parser(
        "wait-touch",
        help="Pulse warm amber and block until user taps lamp to approve or swipes down to reject.",
    )
    p_wt.add_argument("--host", default=None)
    p_wt.add_argument("--port", type=int, default=3380)
    p_wt.add_argument("--timeout", type=float, default=60.0)
    p_wt.add_argument("--json", action="store_true")

    p_pres = sub.add_parser(
        "presence",
        help="Configure or inspect BLE + Android Wi-Fi 'Sit-to-Wake' proximity on ESP32.",
    )
    p_pres.add_argument("--host", required=True)
    p_pres.add_argument("--port", type=int, default=3380)
    pres_en = p_pres.add_mutually_exclusive_group()
    pres_en.add_argument("--enable", action="store_true")
    pres_en.add_argument("--disable", action="store_true")
    p_pres.add_argument("--phone-ip", default=None, help="Zero-app Android LAN IP on Wi-Fi.")
    p_pres.add_argument("--ble-filter", default=None, help="BLE name or UUID hex substring.")
    p_pres.add_argument("--rssi-threshold", type=int, default=None)
    p_pres.add_argument("--auto-off-s", type=int, default=None)
    p_pres.add_argument("--wake-kelvin", type=int, default=None)
    p_pres.add_argument("--wake-bright", type=int, default=None)

    p_cal = sub.add_parser(
        "calendar-watch",
        help="Check .ics/JSON calendar events and trigger a 5-minute meeting warning on the lamp.",
    )
    p_cal.add_argument("--host", default=None)
    p_cal.add_argument("--port", type=int, default=3380)
    p_cal.add_argument("--ics-file", type=Path, default=None)
    p_cal.add_argument("--ics-url", default=None)
    p_cal.add_argument("--events-json", type=Path, default=None)
    p_cal.add_argument("--lead-minutes", type=float, default=5.0)
    p_cal.add_argument("--state-file", type=Path, default=None)
    p_cal.add_argument("--now-iso", default=None)
    p_cal.add_argument("--json", action="store_true")

    p_wproxy = sub.add_parser(
        "web-proxy",
        help="Run a localhost HTTP reverse proxy to the ESP32 Web UI (for Tailscale Serve HTTPS).",
    )
    p_wproxy.add_argument("--listen-host", default="127.0.0.1")
    p_wproxy.add_argument("--listen-port", type=int, default=13380)
    p_wproxy.add_argument("--target-host", default="dlight.local")
    p_wproxy.add_argument("--target-port", type=int, default=3380)
    p_wproxy.add_argument("--max-requests", type=int, default=None)

    return parser


def main(
    argv: list[str] | None = None,
    *,
    hid_backend: HIDBackend | None = None,
) -> int:
    args = build_parser().parse_args(argv)
    cmd_name = args.subcmd or "monitor"

    if cmd_name == "verify-backup":
        manifest, _ = BackupBundle.verify_and_load(Path(args.bundle))
        if args.json:
            print(json.dumps(manifest.to_dict(), indent=2))
        else:
            print(
                f"VERIFIED OK: mac={manifest.mac_address} size={manifest.flash_size_bytes}B "
                f"sha256={manifest.flash_sha256}"
            )
        return 0

    if cmd_name == "analyze-dump":
        report = inspect_esp32_dump_artifact(Path(args.image))
        if args.json:
            print(json.dumps(report, indent=2))
        else:
            for app in report["apps"]:
                part_tag = f"[{app['partition']}] " if "partition" in app else ""
                print(
                    f"App {part_tag}{app['project_name']} v{app['version']} "
                    f"(IDF {app['idf_ver']}, {app['compile_date']} {app['compile_time']})"
                )
            for p in report["partitions"]:
                print(
                    f"{p['label']:14s} type={p['type']} sub={p['subtype']} "
                    f"offset={p['offset_hex']} size={p['size_bytes']}B"
                )
            if report["ged7_hardware_profile"]:
                print("GED7 Pinout:", json.dumps(report["ged7_hardware_profile"]))
        return 0

    if cmd_name == "wifi-backup":
        # Pure Wi-Fi HTTP backup: MG84FL54BD EasyPOD_UART bridges directly to ESP32, so USB
        # 0x55AA queries are unavailable until ota_1 knows the board's UART GPIO mapping!
        manifest = capture_wifi_backup_and_confirm(
            host=str(args.host),
            port=int(args.port),
            bundle_path=Path(args.output),
            rollback_after_backup=bool(args.rollback_after_backup),
        )
        print(json.dumps(manifest.to_dict(), indent=2))
        return 0

    if cmd_name == "wifi-ota":
        fw_bytes = Path(args.firmware).read_bytes()
        if args.via_tcp_3333:
            if not args.advertise_host or not args.backup_bundle:
                raise ValueError("--via-tcp-3333 requires --advertise-host and --backup-bundle")
            did = extract_factory_device_id(Path(args.backup_bundle))
            res_ota = push_wifi_ota_tcp3333(
                str(args.host),
                fw_bytes,
                advertise_host=str(args.advertise_host),
                device_id=did,
                port=int(args.port) if args.port is not None else 3333,
                wait_s=float(args.wait_s),
                consent_acknowledged=bool(args.i_accept_ota_risk),
            )
        else:
            res_ota = push_wifi_ota_http(
                str(args.host),
                fw_bytes,
                port=int(args.port) if args.port is not None else 3380,
                allow_overwrite_ota0=bool(args.allow_overwrite_ota0),
                consent_acknowledged=bool(args.i_accept_ota_risk),
            )
        print(json.dumps(res_ota, indent=2))
        return 0

    if cmd_name == "web-proxy":
        proxy_cfg = LampReverseProxyConfig(
            listen_host=str(args.listen_host),
            listen_port=int(args.listen_port),
            target_host=str(args.target_host),
            target_port=int(args.target_port),
        )
        proxy_srv = create_lamp_proxy_server(proxy_cfg)
        try:
            max_req: int | None = args.max_requests
            if max_req is None:
                proxy_srv.serve_forever()
            else:
                for _ in range(max_req):
                    proxy_srv.handle_request()
        finally:
            proxy_srv.server_close()
        return 0

    def _resolve_hid() -> HIDBackend:
        return hid_backend if hid_backend is not None else create_default_hid_backend()

    use_color = sys.stdout.isatty() and not getattr(args, "json", False)

    if cmd_name in ("info", "state") and getattr(args, "host", None):
        http_drv = StandaloneHttpLampDriver(str(args.host), port=int(args.port))
        route = "/api/info" if cmd_name == "info" else "/api/state"
        payload = http_drv._request_json("GET", route)
        print(json.dumps(payload, indent=2 if args.json else None))
        return 0

    if cmd_name == "lan-info" and (args.device_id or args.backup_bundle):
        lid = (
            str(args.device_id)
            if args.device_id
            else extract_factory_device_id(Path(args.backup_bundle))
        )
        lan = DLightLanClient(str(args.host), lid, port=int(args.port))
        d_info = dict(lan.query_device_info())
        d_states = dict(lan.query_device_states())
        d_info.pop("deviceId", None)
        d_states.pop("deviceId", None)
        print(json.dumps({"info": d_info, "states": d_states}, indent=2))
        return 0

    try:
        if cmd_name in ("fx", "mcp", "roll", "wait-touch", "presence", "calendar-watch"):
            driver: AgentLampDriver = (
                StandaloneHttpLampDriver(str(args.host), port=int(args.port))
                if args.host
                else UsbHidLampDriver(
                    _resolve_hid(),
                    step_delay_s=float(getattr(args, "step_delay", 0.09)),
                )
            )
            if cmd_name == "mcp":
                McpStdioServer(driver).serve_streams(sys.stdin, sys.stdout)
                return 0
            if cmd_name == "wait-touch":
                res_wt = driver.wait_for_touch(timeout_s=float(args.timeout))
                print(json.dumps(res_wt, indent=2 if args.json else None))
                return 0 if res_wt.get("decision") == "approved" else 1
            if cmd_name == "presence":
                en_flag = True if args.enable else (False if args.disable else None)
                res_pr = driver.configure_presence(
                    enabled=en_flag,
                    rssi_threshold_dbm=args.rssi_threshold,
                    auto_off_timeout_s=args.auto_off_s,
                    wake_kelvin=args.wake_kelvin,
                    wake_brightness_pct=args.wake_bright,
                    ble_filter=args.ble_filter,
                    phone_ip=args.phone_ip,
                )
                print(json.dumps(res_pr, indent=2))
                return 0
            if cmd_name == "calendar-watch":
                cal_events: list[CalendarEvent] = []
                if args.ics_file is not None:
                    cal_events.extend(
                        parse_ics_events(Path(args.ics_file).read_text(encoding="utf-8"))
                    )
                if args.ics_url:
                    cal_events.extend(parse_ics_events(fetch_ics_url(str(args.ics_url))))
                if args.events_json is not None:
                    raw_items = json.loads(Path(args.events_json).read_text(encoding="utf-8"))
                    items = raw_items.get("value", []) if isinstance(raw_items, dict) else raw_items
                    cal_events.extend(parse_json_events(items))
                now_dt = (
                    datetime.fromisoformat(str(args.now_iso).replace("Z", "+00:00"))
                    if args.now_iso
                    else None
                )
                fired = check_and_alert_upcoming_meetings(
                    cal_events,
                    driver,
                    now_utc=now_dt,
                    lead_minutes=float(args.lead_minutes),
                    state_file=args.state_file,
                )
                out_obj = {"checked_events": len(cal_events), "triggered": fired}
                print(json.dumps(out_obj, indent=2 if args.json else None))
                return 0
            if cmd_name == "roll":
                res_roll = driver.roll_spectrum(
                    start_kelvin=int(args.start_kelvin),
                    end_kelvin=int(args.end_kelvin),
                    start_brightness_pct=int(args.start_bright),
                    end_brightness_pct=int(args.end_bright),
                    duration_s=float(args.duration),
                    cycles=int(args.cycles),
                    pendulum=not bool(args.one_way),
                    steps=args.steps,
                )
                if args.json:
                    print(json.dumps(res_roll, indent=2))
                else:
                    print(f"Completed spectrum roll: {json.dumps(res_roll)}")
                return 0
            res_fx = driver.signal_event(str(args.event), cycles=args.cycles)
            if args.json:
                print(json.dumps(res_fx, indent=2))
            else:
                print(f"Triggered {args.event}: {json.dumps(res_fx)}")
            return 0

        backend: HIDBackend = _resolve_hid()
        with backend as active:
            client = DLightUsbClient(active)
            if cmd_name == "info":
                info = client.get_device_info()
                if args.json:
                    print(json.dumps(info.to_public_dict(), indent=2))
                else:
                    print(f"Manufacturer : {info.manufacturer}")
                    print(f"Model        : {info.model}")
                    print(f"Serial       : {info.serial}")
                    print(f"Device ID    : {info.device_id}  (SoftAP: GLAMP_{info.device_id})")
                    print(f"Wi-Fi MAC    : {info.mac_address}")
                    print(f"FW/HW Header : {info.header_hex}")
                return 0

            if cmd_name == "state":
                st = client.get_state()
                print(
                    format_frame_json(st)
                    if args.json
                    else format_frame_line(st, use_color=use_color)
                )
                return 0

            if cmd_name == "set":
                pwr_val: bool | None = True if args.on else (False if args.off else None)
                updated = client.set_state(
                    power=pwr_val,
                    brightness=args.bright,
                    color_temp_raw=args.temp,
                )
                print(
                    format_frame_json(updated)
                    if args.json
                    else format_frame_line(updated, use_color=use_color)
                )
                return 0

            if cmd_name == "lut":
                table_id, entries = client.get_pwm_lut(args.table)
                if args.json:
                    print(
                        json.dumps(
                            {
                                "table_id": table_id,
                                "entries": [
                                    {"step": i + 1, "warm": e.warm_duty, "cool": e.cool_duty}
                                    for i, e in enumerate(entries)
                                ],
                            },
                            indent=2,
                        )
                    )
                else:
                    first = f"({entries[0].warm_duty},{entries[0].cool_duty})"
                    last = f"({entries[-1].warm_duty},{entries[-1].cool_duty})"
                    print(f"PWM LUT #{table_id} (100 steps): step1={first} .. step100={last}")
                return 0

            if cmd_name == "usb-json":
                reply = dict(client.send_esp32_json(args.type, extra={"commands": []}))
                reply.pop("deviceId", None)
                print(json.dumps(reply, indent=2))
                return 0

            if cmd_name == "wifi-provision":
                pw = (
                    sys.stdin.readline().rstrip("\r\n")
                    if args.password_stdin
                    else getpass.getpass(f"Wi-Fi password for {args.ssid!r}: ")
                )
                res = dict(client.provision_wifi_usb(args.ssid, pw))
                res.pop("deviceId", None)
                print(json.dumps(res, indent=2))
                return 0

            if cmd_name == "reboot":
                ip = client.reboot_esp32(wait_for_ip_s=float(args.wait_ip))
                if args.json:
                    print(json.dumps({"rebooted": True, "ip_address": ip}, indent=2))
                else:
                    print(f"ESP32 rebooted (ip={ip or 'not observed within window'})")
                return 0

            if cmd_name == "usb-ota-probe":
                with UsbOtaServer(
                    firmware_bytes=None, advertise_host=str(args.advertise_host)
                ) as srv:
                    ack = dict(client.trigger_usb_ota_update(srv.ota_url))
                    ack.pop("deviceId", None)
                    time.sleep(max(0.0, float(args.wait_s)))
                    hits = [
                        {
                            "client_ip": r.client_ip,
                            "path": r.path,
                            "user_agent": r.user_agent,
                            "detected_radio_sdk": r.detected_radio_sdk,
                        }
                        for r in srv.requests_seen
                    ]
                print(json.dumps({"usb_ack": ack, "http_404_hits": hits}, indent=2))
                return 0

            if cmd_name == "usb-ota":
                fw_bytes = Path(args.firmware).read_bytes()
                with UsbOtaServer(
                    firmware_bytes=fw_bytes,
                    advertise_host=str(args.advertise_host),
                    consent_acknowledged=bool(args.i_accept_ota_risk),
                ) as srv:
                    ack = dict(client.trigger_usb_ota_update(srv.ota_url))
                    ack.pop("deviceId", None)
                    time.sleep(max(0.0, float(args.wait_s)))
                    hits = [
                        {
                            "client_ip": r.client_ip,
                            "path": r.path,
                            "user_agent": r.user_agent,
                            "detected_radio_sdk": r.detected_radio_sdk,
                        }
                        for r in srv.requests_seen
                    ]
                print(json.dumps({"usb_ack": ack, "ota_http_hits": hits}, indent=2))
                if not hits:
                    print(
                        "Error: Lamp ACKed USB UPDATE but never fetched firmware URL.",
                        file=sys.stderr,
                    )
                    return 1
                return 0

            if cmd_name == "lan-info":
                lid = client.get_device_info().local_device_id
                lan = DLightLanClient(str(args.host), lid, port=int(args.port))
                d_info = dict(lan.query_device_info())
                d_states = dict(lan.query_device_states())
                d_info.pop("deviceId", None)
                d_states.pop("deviceId", None)
                print(json.dumps({"info": d_info, "states": d_states}, indent=2))
                return 0

            # Default: monitor mode
            duration: float | None = getattr(args, "duration", None)
            json_out: bool = getattr(args, "json", False)
            if getattr(args, "raw_chunks", False):
                client = DLightUsbClient(
                    active,
                    on_chunk=lambda rid, pl: print(
                        f"[rid=0x{rid:02x} len={len(pl)}] {pl.hex()}", flush=True
                    ),
                )
            stop = False

            def _on_sigint(_sig: int, _frm: object) -> None:
                nonlocal stop
                stop = True
                active.stop()

            prev = signal.signal(signal.SIGINT, _on_sigint)
            client.send(OPCODE_GET_STATE)
            deadline = (time.monotonic() + duration) if duration is not None else None
            try:
                while not stop and not active.disconnected:
                    step = 0.25
                    if deadline is not None:
                        rem = deadline - time.monotonic()
                        if rem <= 0:
                            break
                        step = min(step, rem)
                    for frm in client.poll_frames(step):
                        print(
                            format_frame_json(frm)
                            if json_out
                            else format_frame_line(frm, use_color=use_color),
                            flush=True,
                        )
            finally:
                signal.signal(signal.SIGINT, prev)
            return 0
    except FileNotFoundError as exc:
        print(f"Error: {exc}", file=sys.stderr)
        return 1

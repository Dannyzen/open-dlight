"""Unit tests for the open-dlight MCP stdio server, HTTP/USB drivers, and CLI `fx`/`mcp`."""

from __future__ import annotations

import io
import json
import threading
from http.server import BaseHTTPRequestHandler, HTTPServer
from typing import Any

import pytest

import open_dlight
from open_dlight.cli import main as cli_main
from open_dlight.codec import (
    OPCODE_ACK,
    OPCODE_GET_INFO,
    OPCODE_GET_STATE,
    OPCODE_SET_STATE,
    build_frame,
)
from open_dlight.mcp_server import (
    AGENT_SIGNAL_PRESETS,
    McpStdioServer,
    StandaloneHttpLampDriver,
    UsbHidLampDriver,
    kelvin_to_slider,
    slider_to_kelvin,
)
from open_dlight.usb_hid import MockHIDBackend


def _make_usb_mock() -> MockHIDBackend:
    mock = MockHIDBackend()
    state = {"on": False, "slider": 50, "bri": 40}

    def responder(opcode: int, payload: bytes, seq: int) -> list[bytes]:
        if opcode == OPCODE_GET_INFO:
            hdr = bytes([1, 3, 0, 4, 1, 2, 0])
            fields = [
                b"GLAMP001",
                b"SER12345",
                b"Google",
                b"AABBCC",
                b"SECRET_LOCAL_TOKEN",
                b"083AF2AABBCC",
            ]
            body = hdr + b"".join(bytes([len(f)]) + f for f in fields)
            return [build_frame(OPCODE_GET_INFO, body, seq=seq)]
        if opcode == OPCODE_GET_STATE:
            pl = bytes([1 if state["on"] else 0, state["slider"], state["bri"]])
            return [build_frame(OPCODE_GET_STATE, pl, seq=seq)]
        if opcode == OPCODE_SET_STATE and len(payload) == 3:
            state["on"] = payload[0] != 0
            state["slider"] = payload[1]
            state["bri"] = payload[2]
            return [build_frame(OPCODE_ACK, b"", seq=seq)]
        return []

    mock.set_responder(responder)
    return mock


def test_kelvin_slider_roundtrip_and_bounds() -> None:
    assert kelvin_to_slider(6000) == 0
    assert kelvin_to_slider(2600) == 100
    assert slider_to_kelvin(0) == 6000
    assert slider_to_kelvin(100) == 2600
    with pytest.raises(ValueError, match="2600"):
        kelvin_to_slider(1800)
    with pytest.raises(ValueError, match=r"0\.\.100"):
        slider_to_kelvin(105)


def test_mcp_stdio_jsonrpc_lifecycle_usb_driver_redacts_secrets() -> None:
    mock = _make_usb_mock()
    driver = UsbHidLampDriver(mock, step_delay_s=0.0)
    server = McpStdioServer(driver)

    requests = [
        {"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}},
        {"jsonrpc": "2.0", "method": "notifications/initialized"},
        {"jsonrpc": "2.0", "id": 2, "method": "ping"},
        {"jsonrpc": "2.0", "id": 21, "method": "resources/list"},
        {"jsonrpc": "2.0", "id": 22, "method": "prompts/list"},
        {"jsonrpc": "2.0", "id": 3, "method": "tools/list"},
        {
            "jsonrpc": "2.0",
            "id": 4,
            "method": "tools/call",
            "params": {"name": "dlight_get_status", "arguments": {}},
        },
        {
            "jsonrpc": "2.0",
            "id": 5,
            "method": "tools/call",
            "params": {
                "name": "dlight_set_light",
                "arguments": {"brightness_pct": 65, "kelvin": 3000},
            },
        },
        {
            "jsonrpc": "2.0",
            "id": 6,
            "method": "tools/call",
            "params": {
                "name": "dlight_signal_agent_event",
                "arguments": {"event": "task_complete_cool_chime", "cycles": 1},
            },
        },
        {
            "jsonrpc": "2.0",
            "id": 7,
            "method": "tools/call",
            "params": {
                "name": "dlight_signal_agent_event",
                "arguments": {"event": "focus_daylight_5200k"},
            },
        },
        {
            "jsonrpc": "2.0",
            "id": 8,
            "method": "tools/call",
            "params": {
                "name": "dlight_set_light",
                "arguments": {"brightness_pct": 140},
            },
        },
        {
            "jsonrpc": "2.0",
            "id": 9,
            "method": "tools/call",
            "params": {"name": "nonexistent_tool", "arguments": {}},
        },
        {
            "jsonrpc": "2.0",
            "id": 91,
            "method": "tools/call",
            "params": {
                "name": "dlight_roll_spectrum",
                "arguments": {
                    "start_kelvin": 2600,
                    "end_kelvin": 5000,
                    "duration_s": 0.03,
                    "pendulum": False,
                },
            },
        },
        {"jsonrpc": "2.0", "id": 10, "method": "unknown/method"},
    ]
    in_stream = io.StringIO("\n".join(json.dumps(r) for r in requests) + "\n\n")
    out_stream = io.StringIO()
    server.serve_streams(in_stream, out_stream)

    raw_out = out_stream.getvalue()
    assert "SECRET_LOCAL_TOKEN" not in raw_out
    lines = [json.loads(line) for line in raw_out.strip().splitlines()]
    assert len(lines) == 13
    by_id = {m["id"]: m for m in lines}

    assert by_id[1]["result"]["serverInfo"]["name"] == "open-dlight"
    assert by_id[1]["result"]["serverInfo"]["version"] == open_dlight.__version__
    assert open_dlight.__version__ != "0.2.0"

    # Malformed JSON line must emit JSON-RPC -32700 Parse error without crashing serve_streams!
    bad_out = io.StringIO()
    server.serve_streams(io.StringIO("{not-json\n"), bad_out)
    parse_err = json.loads(bad_out.getvalue().strip())
    assert parse_err["error"]["code"] == -32700
    assert by_id[2]["result"] == {}
    assert by_id[21]["result"] == {"resources": []}
    assert by_id[22]["result"] == {"prompts": []}
    tool_names = {t["name"] for t in by_id[3]["result"]["tools"]}
    assert tool_names == {
        "dlight_get_status",
        "dlight_set_light",
        "dlight_signal_agent_event",
        "dlight_roll_spectrum",
        "dlight_wait_for_touch",
        "dlight_configure_presence",
    }

    # Off-safe staging on id=5 left `on == False`!
    set_payload = json.loads(by_id[5]["result"]["content"][0]["text"])
    assert set_payload["on"] is False
    assert set_payload["brightness_pct"] == 65

    # Finite `task_complete_cool_chime` on id=6 ran and restored off-safe state!
    sig_payload = json.loads(by_id[6]["result"]["content"][0]["text"])
    assert sig_payload["event"] == "task_complete_cool_chime"
    assert sig_payload["restored_state"]["on"] is False

    # Steady `focus_daylight_5200k` on id=7 turned lamp ON at 5200K
    focus_payload = json.loads(by_id[7]["result"]["content"][0]["text"])
    assert focus_payload["on"] is True
    assert focus_payload["color_temp_kelvin"] == 5200

    # Out-of-range brightness & unknown tool return `isError: True`
    assert by_id[8]["result"]["isError"] is True
    assert by_id[9]["result"]["isError"] is True
    roll_payload = json.loads(by_id[91]["result"]["content"][0]["text"])
    assert roll_payload["pendulum"] is False
    assert by_id[10]["error"]["code"] == -32601

    # Continuous preset (`cycles == 0` default) on USB executes bounded 2 cycles & unknown raises
    res_cont = driver.signal_event("thinking_warm_breathe")
    assert res_cont["cycles_executed"] == 2
    with pytest.raises(ValueError, match="Unknown agent event"):
        driver.signal_event("bad_event")


def test_standalone_http_driver_and_cli_fx_subcommand(
    capsys: pytest.CaptureFixture[str], monkeypatch: pytest.MonkeyPatch
) -> None:
    recorded: list[dict[str, Any]] = []

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, _fmt: str, *_args: object) -> None:
            return

        def do_GET(self) -> None:
            if self.path == "/api/error":
                self.send_response(400)
                self.end_headers()
                self.wfile.write(b"bad req")
                return
            body = {
                "project": "open_dlight",
                "version": "0.2.0",
                "on": True,
                "brightness_pct": 70,
                "color_temp_kelvin": 4200,
                "waveform": "none",
            }
            raw = json.dumps(body).encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(raw)))
            self.end_headers()
            self.wfile.write(raw)

        def do_POST(self) -> None:
            ln = int(self.headers.get("Content-Length", "0"))
            req_json = json.loads(self.rfile.read(ln).decode("utf-8"))
            recorded.append(req_json)
            resp = {
                "on": req_json.get("on", True),
                "brightness_pct": req_json.get("brightness_pct", 85),
                "color_temp_kelvin": req_json.get("color_temp_kelvin", 6000),
                "waveform": req_json.get("waveform", "none"),
            }
            raw = json.dumps(resp).encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(raw)))
            self.end_headers()
            self.wfile.write(raw)

    httpd = HTTPServer(("127.0.0.1", 0), Handler)
    port = httpd.server_address[1]
    t = threading.Thread(target=httpd.serve_forever, daemon=True)
    t.start()
    try:
        drv = StandaloneHttpLampDriver("127.0.0.1", port=port)
        st = drv.get_status()
        assert st["project"] == "open_dlight"
        upd = drv.set_light(on=None, brightness_pct=None, kelvin=None)
        assert upd["waveform"] == "none"
        upd2 = drv.set_light(on=True, brightness_pct=80, kelvin=4800)
        assert upd2["color_temp_kelvin"] == 4800
        with pytest.raises(ValueError, match="Unknown agent event"):
            drv.signal_event("invalid")
        with pytest.raises(RuntimeError, match="HTTP 400"):
            drv._request_json("GET", "/api/error")

        for preset_name in AGENT_SIGNAL_PRESETS:
            rc = cli_main(
                [
                    "fx",
                    preset_name,
                    "--host",
                    "127.0.0.1",
                    "--port",
                    str(port),
                ]
            )
            assert rc == 0
        out = capsys.readouterr().out
        assert "Triggered needs_approval_amber_pulse" in out

        assert (
            cli_main(
                [
                    "roll",
                    "--host",
                    "127.0.0.1",
                    "--port",
                    str(port),
                    "--duration",
                    "0.04",
                    "--steps",
                    "4",
                ]
            )
            == 0
        )
        assert "Completed spectrum roll" in capsys.readouterr().out
        assert drv.roll_spectrum(duration_s=0.04, pendulum=False)["pendulum"] is False

        # Also test `open-dlight mcp --host ...` via monkeypatched stdin
        monkeypatch.setattr(
            "sys.stdin",
            io.StringIO('{"jsonrpc":"2.0","id":1,"method":"ping"}\n'),
        )
        assert cli_main(["mcp", "--host", "127.0.0.1", "--port", str(port)]) == 0
        mcp_out = json.loads(capsys.readouterr().out.strip())
        assert mcp_out["result"] == {}

        # CLI `info --host` and `state --host` work seamlessly over HTTP :3380!
        assert cli_main(["info", "--host", "127.0.0.1", "--port", str(port), "--json"]) == 0
        assert json.loads(capsys.readouterr().out)["project"] == "open_dlight"
        assert cli_main(["state", "--host", "127.0.0.1", "--port", str(port), "--json"]) == 0
        assert json.loads(capsys.readouterr().out)["on"] is True
    finally:
        httpd.shutdown()
        httpd.server_close()


def test_cli_fx_usb_path(capsys: pytest.CaptureFixture[str]) -> None:
    mock = _make_usb_mock()
    rc = cli_main(
        ["fx", "needs_approval_amber_pulse", "--cycles", "1", "--step-delay", "0.001", "--json"],
        hid_backend=mock,
    )
    assert rc == 0
    parsed = json.loads(capsys.readouterr().out)
    assert parsed["event"] == "needs_approval_amber_pulse"

    # Verify USB roll_spectrum + MCP resources/list & prompts/list + dlight_roll_spectrum tool call
    rc_roll = cli_main(
        [
            "roll",
            "--start-kelvin",
            "2600",
            "--end-kelvin",
            "6000",
            "--duration",
            "0.05",
            "--steps",
            "4",
            "--json",
        ],
        hid_backend=mock,
    )
    assert rc_roll == 0
    roll_out = json.loads(capsys.readouterr().out)
    assert roll_out["frames_sent"] >= 4

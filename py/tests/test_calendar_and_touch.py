"""TDD unit tests for 5-minute calendar meeting alerts, Tap-to-Approve, and BLE/Android presence."""

from __future__ import annotations

import json
import threading
from datetime import UTC, datetime
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path
from typing import Any

import pytest

from open_dlight.calendar_alert import (
    CalendarEvent,
    check_and_alert_upcoming_meetings,
    fetch_ics_url,
    parse_ics_events,
    parse_json_events,
)
from open_dlight.cli import main as cli_main
from open_dlight.codec import (
    OPCODE_ACK,
    OPCODE_EVENT_STATE,
    OPCODE_GET_STATE,
    OPCODE_SET_STATE,
    build_frame,
)
from open_dlight.mcp_server import (
    McpStdioServer,
    StandaloneHttpLampDriver,
    UsbHidLampDriver,
)
from open_dlight.usb_hid import MockHIDBackend

SAMPLE_ICS = """BEGIN:VCALENDAR
VERSION:2.0
BEGIN:VEVENT
UID:evt-soon-1
SUMMARY:Architecture Sync with Team
DTSTART:20261204T140300Z
DTEND:20261204T143000Z
STATUS:CONFIRMED
END:VEVENT
BEGIN:VEVENT
UID:evt-cancelled-2
SUMMARY:Cancelled Standup
DTSTART:20261204T140200Z
STATUS:CANCELLED
END:VEVENT
BEGIN:VEVENT
UID:evt-later-3
SUMMARY:Afternoon Review
DTSTART;TZID=America/New_York:20261204T110000
END:VEVENT
BEGIN:VEVENT
UID:evt-allday-4
SUMMARY:Company Holiday
DTSTART;VALUE=DATE:20261204
END:VEVENT
END:VCALENDAR
"""


def test_ics_and_json_calendar_5min_alert_deduplication(tmp_path: Path) -> None:
    events = parse_ics_events(SAMPLE_ICS)
    # Cancelled and all-day events are excluded
    assert [e.uid for e in events] == ["evt-soon-1", "evt-later-3"]

    now = datetime(2026, 12, 4, 14, 0, 0, tzinfo=UTC)  # 3 minutes before evt-soon-1!
    state_file = tmp_path / "seen_meetings.json"
    signaled: list[str] = []

    class FakeDriver:
        def get_status(self) -> dict[str, Any]:
            return {}

        def set_light(self, **_kw: Any) -> dict[str, Any]:
            return {}

        def signal_event(self, event: str, *, cycles: int | None = None) -> dict[str, Any]:
            _ = cycles
            signaled.append(event)
            return {"event": event}

        def roll_spectrum(self, **_kw: Any) -> dict[str, Any]:
            return {}

        def wait_for_touch(self, **_kw: Any) -> dict[str, Any]:
            return {}

        def configure_presence(self, **_kw: Any) -> dict[str, Any]:
            return {}

    drv = FakeDriver()
    triggered1 = check_and_alert_upcoming_meetings(
        events,
        drv,
        now_utc=now,
        lead_minutes=5.0,
        state_file=state_file,
    )
    assert len(triggered1) == 1
    assert triggered1[0]["uid"] == "evt-soon-1"
    assert signaled == ["meeting_warning_5m"]

    # Re-running 1 minute later MUST NOT double-alert for evt-soon-1!
    triggered2 = check_and_alert_upcoming_meetings(
        events,
        drv,
        now_utc=datetime(2026, 12, 4, 14, 1, 0, tzinfo=UTC),
        lead_minutes=5.0,
        state_file=state_file,
    )
    assert triggered2 == []
    assert signaled == ["meeting_warning_5m"]

    # Verify Outlook / Google Calendar JSON event parsing too (including Graph start.timeZone!)
    j_events = parse_json_events(
        [
            {
                "id": "graph-1",
                "subject": "Design Review",
                "start": {"dateTime": "2026-12-04T14:04:00Z"},
                "isCancelled": False,
            },
            {
                "id": "graph-ny",
                "subject": "Outlook NY Meeting",
                "start": {
                    "dateTime": "2026-12-04T09:04:00.0000000",
                    "timeZone": "America/New_York",
                },
                "isCancelled": False,
            },
        ]
    )
    assert len(j_events) == 2
    assert j_events[0].summary == "Design Review"
    assert j_events[1].start_utc == datetime(2026, 12, 4, 14, 4, 0, tzinfo=UTC)

    # RFC 5545 VALUE=DATE-TIME + quoted TZID + Windows Exchange TZID must not be dropped or crash!
    apple_exchange_ics = """BEGIN:VCALENDAR
BEGIN:VEVENT
UID:dt-explicit-1
SUMMARY:Apple CalDAV Timed Event
DTSTART;TZID="America/New_York";VALUE=DATE-TIME:20261204T090300
END:VEVENT
BEGIN:VEVENT
UID:dt-win-2
SUMMARY:Exchange Windows TZ Event
DTSTART;TZID="Eastern Standard Time":20261204T090400
END:VEVENT
BEGIN:VEVENT
UID:dt-unknown-tz-3
SUMMARY:Unknown Custom TZ Fallback
DTSTART;TZID="";TZID="Custom/Nonexistent_Zone":20261204T140430
END:VEVENT
END:VCALENDAR
"""
    ae_events = parse_ics_events(apple_exchange_ics)
    assert [e.uid for e in ae_events] == ["dt-explicit-1", "dt-win-2", "dt-unknown-tz-3"]
    assert ae_events[0].start_utc == datetime(2026, 12, 4, 14, 3, 0, tzinfo=UTC)
    assert ae_events[1].start_utc == datetime(2026, 12, 4, 14, 4, 0, tzinfo=UTC)


def test_http_wait_for_touch_presence_and_calendar_cli(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    touch_state: dict[str, Any] = {"seq": 5, "gesture": "none"}
    pres_cfg: dict[str, Any] = {"enabled": False, "phone_ip": ""}
    polls = 0

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, _fmt: str, *_args: object) -> None:
            return

        def do_GET(self) -> None:
            nonlocal polls
            if self.path.startswith("/api/touch"):
                polls += 1
                if polls >= 2:
                    touch_state["seq"] += 1
                    touch_state["gesture"] = "power_tap"
                body: dict[str, Any] = {
                    "touch_seq": touch_state["seq"],
                    "last_gesture": touch_state["gesture"],
                    "on": True,
                    "brightness_pct": 60,
                    "color_temp_kelvin": 3500,
                }
            elif self.path.startswith("/api/presence"):
                body = {"enabled": pres_cfg["enabled"], "phone_ip": pres_cfg["phone_ip"]}
            else:
                body = {
                    "on": True,
                    "brightness_pct": 60,
                    "color_temp_kelvin": 3500,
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
            req = json.loads(self.rfile.read(ln).decode("utf-8"))
            if self.path == "/api/presence":
                pres_cfg.update(req)
                raw = json.dumps(pres_cfg).encode("utf-8")
            else:
                raw = json.dumps(
                    {
                        "on": req.get("on", True),
                        "brightness_pct": req.get("brightness_pct", 60),
                        "color_temp_kelvin": req.get("color_temp_kelvin", 3500),
                        "waveform": req.get("waveform", "none"),
                    }
                ).encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(raw)))
            self.end_headers()
            self.wfile.write(raw)

    httpd = HTTPServer(("127.0.0.1", 0), Handler)
    port = httpd.server_address[1]
    threading.Thread(target=httpd.serve_forever, daemon=True).start()
    try:
        drv = StandaloneHttpLampDriver("127.0.0.1", port=port)
        mcp = McpStdioServer(drv)

        # 1. MCP dlight_wait_for_touch approves on power_tap!
        resp_touch = mcp.handle_message(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "tools/call",
                "params": {
                    "name": "dlight_wait_for_touch",
                    "arguments": {"timeout_s": 1.0, "poll_interval_s": 0.02},
                },
            }
        )
        assert resp_touch is not None
        t_res = json.loads(resp_touch["result"]["content"][0]["text"])
        assert t_res["decision"] == "approved"
        assert t_res["gesture"] == "power_tap"

        # 2. MCP dlight_configure_presence enables Android Wi-Fi + BLE sit-to-wake
        resp_pres = mcp.handle_message(
            {
                "jsonrpc": "2.0",
                "id": 2,
                "method": "tools/call",
                "params": {
                    "name": "dlight_configure_presence",
                    "arguments": {
                        "enabled": True,
                        "rssi_threshold_dbm": -65,
                        "phone_ip": "192.0.2.88",
                        "ble_filter": "Pixel",
                    },
                },
            }
        )
        assert resp_pres is not None
        p_res = json.loads(resp_pres["result"]["content"][0]["text"])
        assert p_res["enabled"] is True
        assert p_res["phone_ip"] == "192.0.2.88"

        # 3. CLI `presence`, `wait-touch`, and `calendar-watch`
        ics_file = tmp_path / "cal.ics"
        ics_file.write_text(SAMPLE_ICS, encoding="utf-8")
        assert (
            cli_main(
                [
                    "calendar-watch",
                    "--host",
                    "127.0.0.1",
                    "--port",
                    str(port),
                    "--ics-file",
                    str(ics_file),
                    "--now-iso",
                    "2026-12-04T14:00:00Z",
                    "--json",
                ]
            )
            == 0
        )
        cal_out = json.loads(capsys.readouterr().out)
        assert len(cal_out["triggered"]) == 1

        # CLI `presence` status + full config flags
        assert (
            cli_main(
                [
                    "presence",
                    "--host",
                    "127.0.0.1",
                    "--port",
                    str(port),
                    "--enable",
                    "--auto-off-s",
                    "300",
                    "--wake-kelvin",
                    "4200",
                    "--wake-bright",
                    "75",
                    "--phone-ip",
                    "192.0.2.88",
                ]
            )
            == 0
        )
        _ = capsys.readouterr()
        assert drv.configure_presence()["enabled"] is True

        # CLI `wait-touch` approval + HTTP rejection/timeout paths
        touch_state["seq"] = 10
        polls = 0
        assert (
            cli_main(
                [
                    "wait-touch",
                    "--host",
                    "127.0.0.1",
                    "--port",
                    str(port),
                    "--timeout",
                    "1.0",
                    "--json",
                ]
            )
            == 0
        )
        wt_out = json.loads(capsys.readouterr().out)
        assert wt_out["decision"] == "approved"

        # CLI `calendar-watch --events-json`
        ev_json_file = tmp_path / "events.json"
        ev_json_file.write_text(
            json.dumps(
                {
                    "value": [
                        {
                            "id": "json-evt-1",
                            "subject": "JSON Sync",
                            "start": "2026-12-04T14:02:00",
                        }
                    ]
                }
            ),
            encoding="utf-8",
        )
        assert (
            cli_main(
                [
                    "calendar-watch",
                    "--host",
                    "127.0.0.1",
                    "--port",
                    str(port),
                    "--events-json",
                    str(ev_json_file),
                    "--now-iso",
                    "2026-12-04T14:00:00Z",
                ]
            )
            == 0
        )
        _ = capsys.readouterr()
    finally:
        httpd.shutdown()
        httpd.server_close()


def test_usb_wait_for_touch_and_calendar_edge_cases(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    # 1. USB swipe-down rejection + power_tap approval + configure_presence error
    for swipe_bri, expected_decision in ((10, "rejected"), (65, "approved")):
        mock = MockHIDBackend()
        state = {"on": True, "slider": 50, "bri": 60}
        get_calls = 0

        def responder(
            opcode: int,
            payload: bytes,
            seq: int,
            *,
            _bri: int = swipe_bri,
            _state: dict[str, Any] = state,
        ) -> list[bytes]:
            nonlocal get_calls
            if opcode == OPCODE_GET_STATE:
                get_calls += 1
                reply = build_frame(
                    OPCODE_GET_STATE,
                    bytes([1 if _state["on"] else 0, _state["slider"], _state["bri"]]),
                    seq=seq,
                )
                if get_calls == 1:
                    ev = build_frame(OPCODE_EVENT_STATE, bytes([1, 50, _bri]), seq=0x44)
                    return [reply, ev]
                return [reply]
            if opcode == OPCODE_SET_STATE and len(payload) == 3:
                _state["on"] = payload[0] != 0
                _state["slider"] = payload[1]
                _state["bri"] = payload[2]
                return [build_frame(OPCODE_ACK, b"", seq=seq)]
            return []

        mock.set_responder(responder)
        drv = UsbHidLampDriver(mock, step_delay_s=0.0)
        res = drv.wait_for_touch(timeout_s=0.2, poll_interval_s=0.01)
        assert res["decision"] == expected_decision

    # Power-tap while dimmed <= 20% (15%) MUST approve, not misclassify as slider_down!
    low_bri_mock = MockHIDBackend()
    low_calls = 0

    def low_bri_responder(opcode: int, payload: bytes, seq: int) -> list[bytes]:
        nonlocal low_calls
        if opcode == OPCODE_GET_STATE:
            low_calls += 1
            reply = build_frame(OPCODE_GET_STATE, bytes([1, 80, 15]), seq=seq)
            if low_calls == 1:
                # User taps power button -> power toggles 1 -> 0 while brightness stays 15
                return [reply, build_frame(OPCODE_EVENT_STATE, bytes([0, 80, 15]), seq=0x55)]
            return [reply]
        if opcode == OPCODE_SET_STATE and len(payload) == 3:
            return [build_frame(OPCODE_ACK, b"", seq=seq)]
        return []

    low_bri_mock.set_responder(low_bri_responder)
    low_res = UsbHidLampDriver(low_bri_mock, step_delay_s=0.0).wait_for_touch(
        timeout_s=0.2, poll_interval_s=0.01
    )
    assert low_res["decision"] == "approved"
    assert low_res["gesture"] == "power_tap"

    low_calls = 0
    pulsed_res = UsbHidLampDriver(low_bri_mock, step_delay_s=0.002).wait_for_touch(
        timeout_s=0.2, poll_interval_s=0.01
    )
    assert pulsed_res["decision"] == "approved"

    with pytest.raises(RuntimeError, match="standalone Pigweed"):
        UsbHidLampDriver(MockHIDBackend()).configure_presence(enabled=True)

    # 2. Folded ICS lines + fetch_ics_url HTTPS fail-closed + JSON edge cases
    folded_ics = (
        "BEGIN:VCALENDAR\r\n"
        "BEGIN:VEVENT\r\n"
        "UID:fold-1\r\n"
        "SUMMARY:Multi-line\r\n"
        "  Folded Title\r\n"
        "DTSTART:20261204T140200Z\r\n"
        "END:VEVENT\r\n"
        "END:VCALENDAR\r\n"
    )
    f_ev = parse_ics_events(folded_ics)
    assert len(f_ev) == 1
    assert f_ev[0].summary == "Multi-line Folded Title"

    j_edge = parse_json_events(
        [
            {"id": "c1", "status": "cancelled", "start": "2026-12-04T14:00:00Z"},
            {"id": "", "start": "2026-12-04T14:00:00Z"},
            {"id": "ok1", "summary": "String Start", "start": "2026-12-04T14:03:00"},
        ]
    )
    assert [e.uid for e in j_edge] == ["ok1"]

    # Cancelled CalendarEvent skipped cleanly
    class NoopDriver:
        def get_status(self) -> dict[str, Any]:
            return {}

        def set_light(self, **_kw: Any) -> dict[str, Any]:
            return {}

        def signal_event(self, _ev: str, *, cycles: int | None = None) -> dict[str, Any]:
            _ = cycles
            return {}

        def roll_spectrum(self, **_kw: Any) -> dict[str, Any]:
            return {}

        def wait_for_touch(self, **_kw: Any) -> dict[str, Any]:
            return {}

        def configure_presence(self, **_kw: Any) -> dict[str, Any]:
            return {}

    assert (
        check_and_alert_upcoming_meetings(
            [
                CalendarEvent(
                    uid="x",
                    summary="x",
                    start_utc=datetime(2026, 12, 4, 14, 2, tzinfo=UTC),
                    is_cancelled=True,
                )
            ],
            NoopDriver(),
            now_utc=datetime(2026, 12, 4, 14, 0, tzinfo=UTC),
        )
        == []
    )

    with pytest.raises(ValueError, match="https://"):
        fetch_ics_url("http://insecure.example.com/cal.ics")

    class FakeResp:
        def __init__(self, status: int, body: bytes) -> None:
            self.status = status
            self._body = body

        def read(self) -> bytes:
            return self._body

    class FakeHTTPSConn:
        status_code = 200

        def __init__(self, host: str, port: int, timeout: float = 8.0) -> None:
            self.host = host
            self.port = port
            self.timeout = timeout
            self.requested_path = ""
            self.closed = False

        def request(self, _method: str, path: str) -> None:
            self.requested_path = path

        def getresponse(self) -> FakeResp:
            return FakeResp(self.status_code, folded_ics.encode("utf-8"))

        def close(self) -> None:
            self.closed = True

    monkeypatch.setattr("open_dlight.calendar_alert.http.client.HTTPSConnection", FakeHTTPSConn)
    fetched = fetch_ics_url("https://cal.example.com/feed.ics?token=pub")
    assert "BEGIN:VCALENDAR" in fetched

    FakeHTTPSConn.status_code = 503
    with pytest.raises(RuntimeError, match="HTTP 503"):
        fetch_ics_url("https://cal.example.com/feed.ics")

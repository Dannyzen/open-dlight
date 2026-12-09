"""Model Context Protocol (MCP) stdio server & semantic agentic light effects for dLight."""

from __future__ import annotations

import http.client
import json
import math
import time
from dataclasses import dataclass
from typing import IO, Any, Protocol

from . import __version__
from .usb_hid import DLightUsbClient, HIDBackend

MIN_KELVIN = 2600
MAX_KELVIN = 6000


@dataclass(frozen=True, slots=True)
class AgentSignalPreset:
    """Semantic Tunable-White (`2600K..6000K`) + temporal waveform preset for AI agents."""

    name: str
    description: str
    # Valid: "none" | "breathe" | "double_pulse" | "candle" | "pomodoro_warmdown" | "sunrise"
    waveform: str
    kelvin: int
    brightness_pct: int
    period_ms: int
    default_cycles: int


AGENT_SIGNAL_PRESETS: dict[str, AgentSignalPreset] = {
    "thinking_warm_breathe": AgentSignalPreset(
        name="thinking_warm_breathe",
        description="Gentle 2900K warm breathing while an agent researches or compiles.",
        waveform="breathe",
        kelvin=2900,
        brightness_pct=65,
        period_ms=2400,
        default_cycles=0,
    ),
    "needs_approval_amber_pulse": AgentSignalPreset(
        name="needs_approval_amber_pulse",
        description="Distinct 2600K warm-amber double pulse requesting human permission/review.",
        waveform="double_pulse",
        kelvin=2600,
        brightness_pct=90,
        period_ms=1100,
        default_cycles=3,
    ),
    "task_complete_cool_chime": AgentSignalPreset(
        name="task_complete_cool_chime",
        description="Crisp 6000K daylight two-beat chime when tests pass or a task completes.",
        waveform="double_pulse",
        kelvin=6000,
        brightness_pct=95,
        period_ms=800,
        default_cycles=2,
    ),
    "ci_failed_alert": AgentSignalPreset(
        name="ci_failed_alert",
        description="Rapid 2600K high-contrast alert pulse when a build or check fails.",
        waveform="double_pulse",
        kelvin=2600,
        brightness_pct=100,
        period_ms=500,
        default_cycles=3,
    ),
    "focus_daylight_5200k": AgentSignalPreset(
        name="focus_daylight_5200k",
        description="Steady high-CRI 5200K daylight at 85% for deep coding/reading.",
        waveform="none",
        kelvin=5200,
        brightness_pct=85,
        default_cycles=0,
        period_ms=1000,
    ),
    "wind_down_2700k": AgentSignalPreset(
        name="wind_down_2700k",
        description="Circadian ramp from 5600K focus light down to 2700K warm evening light.",
        waveform="pomodoro_warmdown",
        kelvin=2700,
        brightness_pct=45,
        period_ms=8000,
        default_cycles=1,
    ),
    "candle_idle": AgentSignalPreset(
        name="candle_idle",
        description="Subtle deterministic 2600K warm ember shimmer for ambient idle presence.",
        waveform="candle",
        kelvin=2600,
        brightness_pct=35,
        period_ms=900,
        default_cycles=0,
    ),
    "meeting_warning_5m": AgentSignalPreset(
        name="meeting_warning_5m",
        description="Calm 4800K crisp daylight 3-breath nudge 5 minutes before a calendar meeting.",
        waveform="breathe",
        kelvin=4800,
        brightness_pct=88,
        period_ms=1600,
        default_cycles=3,
    ),
}


def kelvin_to_slider(kelvin: int) -> int:
    """Map color temperature `2600..6000` K to hardware slider `0..100` (`0`=6000K, `100`=2600K)."""
    if not (MIN_KELVIN <= kelvin <= MAX_KELVIN):
        raise ValueError(f"kelvin must be in {MIN_KELVIN}..{MAX_KELVIN}, got {kelvin}")
    return ((MAX_KELVIN - kelvin) * 100 + 1700) // (MAX_KELVIN - MIN_KELVIN)


def slider_to_kelvin(slider: int) -> int:
    """Map hardware slider `0..100` (`0`=6000K, `100`=2600K) to Kelvin `2600..6000`."""
    if not (0 <= slider <= 100):
        raise ValueError(f"slider must be in 0..100, got {slider}")
    drop = (slider * (MAX_KELVIN - MIN_KELVIN) + 50) // 100
    return MAX_KELVIN - drop


def _validate_brightness(brightness_pct: int) -> int:
    if not (0 <= brightness_pct <= 100):
        raise ValueError(f"brightness_pct must be in 0..100, got {brightness_pct}")
    return brightness_pct


class AgentLampDriver(Protocol):
    """Transport-agnostic control surface backing MCP tools and CLI `fx`."""

    def get_status(self) -> dict[str, Any]: ...

    def set_light(
        self,
        *,
        on: bool | None = None,
        brightness_pct: int | None = None,
        kelvin: int | None = None,
    ) -> dict[str, Any]: ...

    def signal_event(self, event: str, *, cycles: int | None = None) -> dict[str, Any]: ...

    def roll_spectrum(
        self,
        *,
        start_kelvin: int = 2600,
        end_kelvin: int = 6000,
        start_brightness_pct: int = 65,
        end_brightness_pct: int = 90,
        duration_s: float = 6.0,
        cycles: int = 1,
        pendulum: bool = True,
        steps: int | None = None,
    ) -> dict[str, Any]: ...

    def wait_for_touch(
        self, *, timeout_s: float = 60.0, poll_interval_s: float = 0.35
    ) -> dict[str, Any]: ...

    def configure_presence(
        self,
        *,
        enabled: bool | None = None,
        rssi_threshold_dbm: int | None = None,
        auto_off_timeout_s: int | None = None,
        wake_kelvin: int | None = None,
        wake_brightness_pct: int | None = None,
        ble_filter: str | None = None,
        phone_ip: str | None = None,
    ) -> dict[str, Any]: ...


class StandaloneHttpLampDriver:
    """Drives standalone `open_dlight_ged7` firmware (`ota_1`) over HTTP `:3380`."""

    def __init__(self, host: str, *, port: int = 3380, timeout_s: float = 3.0) -> None:
        self._host = host
        self._port = port
        self._timeout_s = timeout_s

    def _request_json(
        self, method: str, path: str, payload: dict[str, Any] | None = None
    ) -> dict[str, Any]:
        conn = http.client.HTTPConnection(self._host, self._port, timeout=self._timeout_s)
        try:
            body = json.dumps(payload, separators=(",", ":")).encode("utf-8") if payload else None
            headers = {"Content-Type": "application/json"} if body is not None else {}
            conn.request(method, path, body=body, headers=headers)
            resp = conn.getresponse()
            raw = resp.read()
            if resp.status >= 400:
                raise RuntimeError(
                    f"HTTP {resp.status} from {self._host}:{self._port}{path}: "
                    f"{raw.decode('utf-8', errors='replace')}"
                )
            parsed: dict[str, Any] = json.loads(raw.decode("utf-8"))
            return parsed
        finally:
            conn.close()

    def get_status(self) -> dict[str, Any]:
        info = self._request_json("GET", "/api/info")
        info["transport"] = f"http://{self._host}:{self._port}"
        return info

    def set_light(
        self,
        *,
        on: bool | None = None,
        brightness_pct: int | None = None,
        kelvin: int | None = None,
    ) -> dict[str, Any]:
        req: dict[str, Any] = {"waveform": "none"}
        if on is not None:
            req["on"] = bool(on)
        if brightness_pct is not None:
            req["brightness_pct"] = _validate_brightness(int(brightness_pct))
        if kelvin is not None:
            _ = kelvin_to_slider(int(kelvin))
            req["color_temp_kelvin"] = int(kelvin)
        return self._request_json("POST", "/api/state", req)

    def signal_event(self, event: str, *, cycles: int | None = None) -> dict[str, Any]:
        if event not in AGENT_SIGNAL_PRESETS:
            raise ValueError(f"Unknown agent event {event!r}; valid={list(AGENT_SIGNAL_PRESETS)}")
        preset = AGENT_SIGNAL_PRESETS[event]
        eff_cycles = preset.default_cycles if cycles is None else max(0, int(cycles))
        if preset.waveform == "none":
            resp = self.set_light(
                on=True,
                brightness_pct=preset.brightness_pct,
                kelvin=preset.kelvin,
            )
        else:
            resp = self._request_json(
                "POST",
                "/api/state",
                {
                    "waveform": preset.waveform,
                    "color_temp_kelvin": preset.kelvin,
                    "brightness_pct": preset.brightness_pct,
                    "period_ms": preset.period_ms,
                    "cycles": eff_cycles,
                },
            )
        return {"event": event, "transport": "standalone_http", "device_state": resp}

    def roll_spectrum(
        self,
        *,
        start_kelvin: int = 2600,
        end_kelvin: int = 6000,
        start_brightness_pct: int = 65,
        end_brightness_pct: int = 90,
        duration_s: float = 6.0,
        cycles: int = 1,
        pendulum: bool = True,
        steps: int | None = None,
    ) -> dict[str, Any]:
        _ = kelvin_to_slider(int(start_kelvin))
        _ = kelvin_to_slider(int(end_kelvin))
        sb = max(1, _validate_brightness(int(start_brightness_pct)))
        eb = max(1, _validate_brightness(int(end_brightness_pct)))
        dur = max(0.02, min(120.0, float(duration_s)))
        cyc = max(1, min(20, int(cycles)))
        total_steps = (
            max(2, int(steps)) if steps is not None else max(8, min(600, round(dur * 22.0)))
        )
        dt = dur / total_steps

        conn = http.client.HTTPConnection(self._host, self._port, timeout=self._timeout_s)
        last_resp: dict[str, Any] = {}
        frames_sent = 0
        try:
            for i in range(total_steps + 1):
                u = (i / total_steps) * cyc
                frac = u - math.floor(u) if i < total_steps else (0.0 if pendulum else 1.0)
                phase = (
                    (1.0 - math.cos(2.0 * math.pi * frac)) / 2.0
                    if pendulum
                    else (3.0 * frac * frac - 2.0 * frac * frac * frac)
                )
                k = round(start_kelvin + (end_kelvin - start_kelvin) * phase)
                b = round(sb + (eb - sb) * phase)
                raw_body = json.dumps(
                    {"on": True, "brightness_pct": b, "color_temp_kelvin": k},
                    separators=(",", ":"),
                ).encode("utf-8")
                conn.request(
                    "POST",
                    "/api/state",
                    body=raw_body,
                    headers={"Content-Type": "application/json", "Connection": "keep-alive"},
                )
                r = conn.getresponse()
                raw_text = r.read().decode("utf-8", errors="replace")
                if r.status >= 400:
                    raise RuntimeError(f"POST /api/state failed with HTTP {r.status}: {raw_text}")
                last_resp = json.loads(raw_text)
                frames_sent += 1
                if i < total_steps and dt > 0:
                    time.sleep(dt)
        finally:
            conn.close()

        return {
            "transport": "standalone_http",
            "frames_sent": frames_sent,
            "start_kelvin": start_kelvin,
            "end_kelvin": end_kelvin,
            "pendulum": pendulum,
            "final_state": last_resp,
        }

    def wait_for_touch(
        self, *, timeout_s: float = 60.0, poll_interval_s: float = 0.35
    ) -> dict[str, Any]:
        base_state = self._request_json("GET", "/api/state")
        base_touch = self._request_json("GET", "/api/touch")
        base_seq = int(base_touch.get("touch_seq", 0))

        # Pulse warm 2600K amber continuously until user taps or swipes
        self._request_json(
            "POST",
            "/api/state",
            {
                "waveform": "double_pulse",
                "color_temp_kelvin": 2600,
                "brightness_pct": 90,
                "period_ms": 1100,
                "cycles": 0,
            },
        )
        deadline = time.monotonic() + max(0.05, float(timeout_s))
        step = max(0.01, float(poll_interval_s))
        decision = "timeout"
        gesture = "none"

        while time.monotonic() < deadline:
            time.sleep(step)
            cur = self._request_json("GET", "/api/touch")
            if int(cur.get("touch_seq", 0)) > base_seq:
                gesture = str(cur.get("last_gesture", "power_tap"))
                decision = "rejected" if gesture == "slider_down" else "approved"
                if decision == "approved":
                    self.signal_event("task_complete_cool_chime", cycles=1)
                    time.sleep(min(0.4, max(0.02, float(timeout_s) * 0.2)))
                break

        restored = self.set_light(
            on=bool(base_state.get("on", False)),
            brightness_pct=int(base_state.get("brightness_pct", 50)),
            kelvin=int(base_state.get("color_temp_kelvin", 4000)),
        )
        return {
            "decision": decision,
            "gesture": gesture,
            "transport": "standalone_http",
            "restored_state": restored,
        }

    def configure_presence(
        self,
        *,
        enabled: bool | None = None,
        rssi_threshold_dbm: int | None = None,
        auto_off_timeout_s: int | None = None,
        wake_kelvin: int | None = None,
        wake_brightness_pct: int | None = None,
        ble_filter: str | None = None,
        phone_ip: str | None = None,
    ) -> dict[str, Any]:
        patch: dict[str, Any] = {}
        if enabled is not None:
            patch["enabled"] = bool(enabled)
        if rssi_threshold_dbm is not None:
            patch["rssi_threshold_dbm"] = int(rssi_threshold_dbm)
        if auto_off_timeout_s is not None:
            patch["auto_off_timeout_s"] = max(5, int(auto_off_timeout_s))
        if wake_kelvin is not None:
            _ = kelvin_to_slider(int(wake_kelvin))
            patch["wake_kelvin"] = int(wake_kelvin)
        if wake_brightness_pct is not None:
            patch["wake_brightness_pct"] = max(1, _validate_brightness(int(wake_brightness_pct)))
        if ble_filter is not None:
            patch["ble_filter"] = str(ble_filter)[:31]
        if phone_ip is not None:
            patch["phone_ip"] = str(phone_ip)[:19]
        if not patch:
            return self._request_json("GET", "/api/presence")
        return self._request_json("POST", "/api/presence", patch)


class UsbHidLampDriver:
    """Drives either stock `Google_Lamp` `v3.0.4` or standalone Pigweed over USB `0x55AA`."""

    def __init__(self, backend_factory: HIDBackend, *, step_delay_s: float = 0.09) -> None:
        self._backend = backend_factory
        self._step_delay_s = max(0.0, step_delay_s)

    def get_status(self) -> dict[str, Any]:
        with self._backend as active:
            client = DLightUsbClient(active)
            info = client.get_device_info().to_public_dict()
            st = client.get_state()
            slider = st.color_temp_raw if st.color_temp_raw is not None else 50
            return {
                "transport": "usb_hid_0x55aa",
                "device": info,
                "on": bool(st.power),
                "brightness_pct": st.brightness if st.brightness is not None else 0,
                "slider_0_100": slider,
                "color_temp_kelvin": slider_to_kelvin(min(100, max(0, slider))),
            }

    def set_light(
        self,
        *,
        on: bool | None = None,
        brightness_pct: int | None = None,
        kelvin: int | None = None,
    ) -> dict[str, Any]:
        slider = kelvin_to_slider(int(kelvin)) if kelvin is not None else None
        bri = _validate_brightness(int(brightness_pct)) if brightness_pct is not None else None
        with self._backend as active:
            client = DLightUsbClient(active)
            updated = client.set_state(power=on, brightness=bri, color_temp_raw=slider)
            res_slider = updated.color_temp_raw if updated.color_temp_raw is not None else 50
            return {
                "transport": "usb_hid_0x55aa",
                "on": bool(updated.power),
                "brightness_pct": updated.brightness if updated.brightness is not None else 0,
                "slider_0_100": res_slider,
                "color_temp_kelvin": slider_to_kelvin(min(100, max(0, res_slider))),
            }

    def signal_event(self, event: str, *, cycles: int | None = None) -> dict[str, Any]:
        if event not in AGENT_SIGNAL_PRESETS:
            raise ValueError(f"Unknown agent event {event!r}; valid={list(AGENT_SIGNAL_PRESETS)}")
        preset = AGENT_SIGNAL_PRESETS[event]
        target_slider = kelvin_to_slider(preset.kelvin)
        eff_cycles = preset.default_cycles if cycles is None else max(1, int(cycles))
        if eff_cycles == 0:
            eff_cycles = 2

        with self._backend as active:
            client = DLightUsbClient(active)
            baseline = client.get_state()
            base_on = bool(baseline.power)
            base_bri = baseline.brightness if baseline.brightness is not None else 50
            base_slider = baseline.color_temp_raw if baseline.color_temp_raw is not None else 50

            if preset.waveform == "none":
                final = client.set_state(
                    power=True,
                    brightness=preset.brightness_pct,
                    color_temp_raw=target_slider,
                )
                return {
                    "event": event,
                    "transport": "usb_hid_0x55aa",
                    "on": bool(final.power),
                    "brightness_pct": final.brightness,
                    "color_temp_kelvin": preset.kelvin,
                }

            low_bri = max(5, preset.brightness_pct // 5)
            for _ in range(eff_cycles):
                client.set_state(
                    power=True,
                    brightness=preset.brightness_pct,
                    color_temp_raw=target_slider,
                )
                if self._step_delay_s > 0:
                    time.sleep(self._step_delay_s)
                client.set_state(
                    power=True,
                    brightness=low_bri,
                    color_temp_raw=target_slider,
                )
                if self._step_delay_s > 0:
                    time.sleep(self._step_delay_s)

            restored = client.set_state(
                power=base_on,
                brightness=base_bri,
                color_temp_raw=base_slider,
            )
            return {
                "event": event,
                "transport": "usb_hid_0x55aa",
                "cycles_executed": eff_cycles,
                "restored_state": {
                    "on": bool(restored.power),
                    "brightness_pct": restored.brightness,
                    "color_temp_kelvin": slider_to_kelvin(min(100, max(0, base_slider))),
                },
            }

    def roll_spectrum(
        self,
        *,
        start_kelvin: int = 2600,
        end_kelvin: int = 6000,
        start_brightness_pct: int = 65,
        end_brightness_pct: int = 90,
        duration_s: float = 6.0,
        cycles: int = 1,
        pendulum: bool = True,
        steps: int | None = None,
    ) -> dict[str, Any]:
        _ = kelvin_to_slider(int(start_kelvin))
        _ = kelvin_to_slider(int(end_kelvin))
        sb = max(1, _validate_brightness(int(start_brightness_pct)))
        eb = max(1, _validate_brightness(int(end_brightness_pct)))
        dur = max(0.02, min(120.0, float(duration_s)))
        cyc = max(1, min(20, int(cycles)))
        total_steps = max(2, int(steps)) if steps is not None else max(4, min(120, round(dur * 8)))
        dt = dur / total_steps
        frames_sent = 0

        with self._backend as active:
            client = DLightUsbClient(active)
            last_k = start_kelvin
            last_b = sb
            for i in range(total_steps + 1):
                u = (i / total_steps) * cyc
                frac = u - math.floor(u) if i < total_steps else (0.0 if pendulum else 1.0)
                phase = (
                    (1.0 - math.cos(2.0 * math.pi * frac)) / 2.0
                    if pendulum
                    else (3.0 * frac * frac - 2.0 * frac * frac * frac)
                )
                last_k = round(start_kelvin + (end_kelvin - start_kelvin) * phase)
                last_b = round(sb + (eb - sb) * phase)
                client.set_state(
                    power=True,
                    brightness=last_b,
                    color_temp_raw=kelvin_to_slider(last_k),
                )
                frames_sent += 1
                if i < total_steps and dt > 0:
                    time.sleep(dt)

        return {
            "transport": "usb_hid_0x55aa",
            "frames_sent": frames_sent,
            "start_kelvin": start_kelvin,
            "end_kelvin": end_kelvin,
            "pendulum": pendulum,
            "final_state": {"on": True, "brightness_pct": last_b, "color_temp_kelvin": last_k},
        }

    def wait_for_touch(
        self, *, timeout_s: float = 60.0, poll_interval_s: float = 0.35
    ) -> dict[str, Any]:
        from .codec import OPCODE_EVENT_STATE

        with self._backend as active:
            client = DLightUsbClient(active)
            base = client.get_state()
            base_on = bool(base.power)
            base_bri = base.brightness if base.brightness is not None else 50
            base_slider = base.color_temp_raw if base.color_temp_raw is not None else 50

            deadline = time.monotonic() + max(0.05, float(timeout_s))
            step = max(0.01, float(poll_interval_s))
            decision = "timeout"
            gesture = "none"
            pulse_high = True
            cur_expected_on = base_on

            while time.monotonic() < deadline:
                for frm in client.poll_frames(step):
                    if frm.opcode == OPCODE_EVENT_STATE and frm.crc_valid:
                        if frm.power is not None and bool(frm.power) != cur_expected_on:
                            decision = "approved"
                            gesture = "power_tap"
                        elif frm.brightness is not None and frm.brightness <= 20:
                            decision = "rejected"
                            gesture = "slider_down"
                        else:
                            decision = "approved"
                            gesture = "power_tap"
                        break
                if decision != "timeout":
                    break
                if self._step_delay_s > 0:
                    client.set_state(
                        power=True,
                        brightness=85 if pulse_high else 25,
                        color_temp_raw=100,
                    )
                    cur_expected_on = True
                    pulse_high = not pulse_high

            if decision == "approved" and self._step_delay_s > 0:
                client.set_state(power=True, brightness=95, color_temp_raw=0)
                time.sleep(min(0.25, self._step_delay_s * 2.0))

            client.set_state(power=base_on, brightness=base_bri, color_temp_raw=base_slider)
            return {"decision": decision, "gesture": gesture, "transport": "usb_hid_0x55aa"}

    def configure_presence(
        self,
        *,
        enabled: bool | None = None,
        rssi_threshold_dbm: int | None = None,
        auto_off_timeout_s: int | None = None,
        wake_kelvin: int | None = None,
        wake_brightness_pct: int | None = None,
        ble_filter: str | None = None,
        phone_ip: str | None = None,
    ) -> dict[str, Any]:
        _ = (
            enabled,
            rssi_threshold_dbm,
            auto_off_timeout_s,
            wake_kelvin,
            wake_brightness_pct,
            ble_filter,
            phone_ip,
        )
        raise RuntimeError(
            "BLE/Wi-Fi sit-to-wake presence runs on standalone Pigweed HTTP :3380 (--host <ip>)"
        )


MCP_TOOLS_SCHEMA: list[dict[str, Any]] = [
    {
        "name": "dlight_get_status",
        "description": (
            "Read current power, brightness (0..100%), color temperature (2600..6000K), "
            "and active waveform from the Google dLight desk lamp."
        ),
        "inputSchema": {"type": "object", "properties": {}, "additionalProperties": False},
    },
    {
        "name": "dlight_set_light",
        "description": (
            "Set power, brightness_pct (0..100), and/or tunable-white kelvin (2600=warm amber "
            ".. 6000=crisp daylight). Off-safe: omitting `on` while off stages settings silently."
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "on": {"type": "boolean", "description": "Power lamp on (true) or off (false)."},
                "brightness_pct": {
                    "type": "integer",
                    "minimum": 0,
                    "maximum": 100,
                    "description": "Perceptual brightness percentage (0..100).",
                },
                "kelvin": {
                    "type": "integer",
                    "minimum": MIN_KELVIN,
                    "maximum": MAX_KELVIN,
                    "description": "Tunable-white color temperature in Kelvin (2600..6000).",
                },
            },
            "additionalProperties": False,
        },
    },
    {
        "name": "dlight_signal_agent_event",
        "description": (
            "Trigger an ambient Tunable-White waveform cue on the user's desk lamp to signal "
            "agent status (thinking, needs human approval, task complete, CI failure, focus/rest)."
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "event": {
                    "type": "string",
                    "enum": list(AGENT_SIGNAL_PRESETS.keys()),
                    "description": "Named semantic agent signal preset.",
                },
                "cycles": {
                    "type": "integer",
                    "minimum": 0,
                    "maximum": 100,
                    "description": "Optional cycle count override (0 = continuous on standalone).",
                },
            },
            "required": ["event"],
            "additionalProperties": False,
        },
    },
    {
        "name": "dlight_roll_spectrum",
        "description": (
            "Smoothly crossfade ('roll') the lamp across any tunable-white color temperature "
            "range (2600K Golden Amber .. 6000K Crisp Daylight) and brightness curve."
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "start_kelvin": {"type": "integer", "minimum": MIN_KELVIN, "maximum": MAX_KELVIN},
                "end_kelvin": {"type": "integer", "minimum": MIN_KELVIN, "maximum": MAX_KELVIN},
                "start_brightness_pct": {"type": "integer", "minimum": 1, "maximum": 100},
                "end_brightness_pct": {"type": "integer", "minimum": 1, "maximum": 100},
                "duration_s": {"type": "number", "minimum": 0.1, "maximum": 120.0},
                "cycles": {"type": "integer", "minimum": 1, "maximum": 20},
                "pendulum": {
                    "type": "boolean",
                    "description": "True to roll start->end->start; false for one-way start->end.",
                },
            },
            "additionalProperties": False,
        },
    },
    {
        "name": "dlight_wait_for_touch",
        "description": (
            "Pulse the lamp warm 2600K amber and block until the human physically taps the "
            "lamp base to APPROVE (`power_tap` / `slider_up`) or swipes brightness down <=20% "
            "to REJECT (`slider_down`). Restores previous lamp state afterward."
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "timeout_s": {"type": "number", "minimum": 0.05, "maximum": 600.0},
                "poll_interval_s": {"type": "number", "minimum": 0.01, "maximum": 5.0},
            },
            "additionalProperties": False,
        },
    },
    {
        "name": "dlight_configure_presence",
        "description": (
            "Configure or inspect on-device BLE + Android Wi-Fi 'Sit-to-Wake' proximity "
            "auto-on/auto-off on the ESP32 (`ble_filter` name/UUID and/or zero-app `phone_ip`)."
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "enabled": {"type": "boolean"},
                "rssi_threshold_dbm": {"type": "integer", "minimum": -100, "maximum": -25},
                "auto_off_timeout_s": {"type": "integer", "minimum": 5, "maximum": 86400},
                "wake_kelvin": {"type": "integer", "minimum": MIN_KELVIN, "maximum": MAX_KELVIN},
                "wake_brightness_pct": {"type": "integer", "minimum": 1, "maximum": 100},
                "ble_filter": {"type": "string"},
                "phone_ip": {"type": "string"},
            },
            "additionalProperties": False,
        },
    },
]


class McpStdioServer:
    """Zero-dependency Model Context Protocol (MCP) JSON-RPC 2.0 server over stdio."""

    def __init__(self, driver: AgentLampDriver) -> None:
        self._driver = driver

    def handle_message(self, msg: dict[str, Any]) -> dict[str, Any] | None:
        method = msg.get("method")
        msg_id = msg.get("id")
        if msg_id is None:
            # JSON-RPC 2.0 notification (e.g., `notifications/initialized`)
            return None

        if method == "initialize":
            params = msg.get("params") or {}
            proto_ver = str(params.get("protocolVersion") or "2024-11-05")
            return {
                "jsonrpc": "2.0",
                "id": msg_id,
                "result": {
                    "protocolVersion": proto_ver,
                    "capabilities": {"tools": {}, "resources": {}, "prompts": {}},
                    "serverInfo": {"name": "open-dlight", "version": __version__},
                },
            }

        if method == "ping":
            return {"jsonrpc": "2.0", "id": msg_id, "result": {}}

        if method == "resources/list":
            return {"jsonrpc": "2.0", "id": msg_id, "result": {"resources": []}}

        if method == "prompts/list":
            return {"jsonrpc": "2.0", "id": msg_id, "result": {"prompts": []}}

        if method == "tools/list":
            return {"jsonrpc": "2.0", "id": msg_id, "result": {"tools": MCP_TOOLS_SCHEMA}}

        if method == "tools/call":
            params = msg.get("params") or {}
            tool_name = params.get("name")
            args = params.get("arguments") or {}
            try:
                if tool_name == "dlight_get_status":
                    payload = self._driver.get_status()
                elif tool_name == "dlight_set_light":
                    payload = self._driver.set_light(
                        on=args.get("on"),
                        brightness_pct=args.get("brightness_pct"),
                        kelvin=args.get("kelvin"),
                    )
                elif tool_name == "dlight_signal_agent_event":
                    payload = self._driver.signal_event(
                        str(args.get("event", "")),
                        cycles=args.get("cycles"),
                    )
                elif tool_name == "dlight_roll_spectrum":
                    payload = self._driver.roll_spectrum(
                        start_kelvin=int(args.get("start_kelvin", 2600)),
                        end_kelvin=int(args.get("end_kelvin", 6000)),
                        start_brightness_pct=int(args.get("start_brightness_pct", 65)),
                        end_brightness_pct=int(args.get("end_brightness_pct", 90)),
                        duration_s=float(args.get("duration_s", 6.0)),
                        cycles=int(args.get("cycles", 1)),
                        pendulum=bool(args.get("pendulum", True)),
                    )
                elif tool_name == "dlight_wait_for_touch":
                    payload = self._driver.wait_for_touch(
                        timeout_s=float(args.get("timeout_s", 60.0)),
                        poll_interval_s=float(args.get("poll_interval_s", 0.35)),
                    )
                elif tool_name == "dlight_configure_presence":
                    payload = self._driver.configure_presence(
                        enabled=args.get("enabled"),
                        rssi_threshold_dbm=args.get("rssi_threshold_dbm"),
                        auto_off_timeout_s=args.get("auto_off_timeout_s"),
                        wake_kelvin=args.get("wake_kelvin"),
                        wake_brightness_pct=args.get("wake_brightness_pct"),
                        ble_filter=args.get("ble_filter"),
                        phone_ip=args.get("phone_ip"),
                    )
                else:
                    raise ValueError(f"Unknown MCP tool: {tool_name!r}")
                return {
                    "jsonrpc": "2.0",
                    "id": msg_id,
                    "result": {
                        "content": [{"type": "text", "text": json.dumps(payload)}],
                        "isError": False,
                    },
                }
            except Exception as exc:
                return {
                    "jsonrpc": "2.0",
                    "id": msg_id,
                    "result": {
                        "content": [{"type": "text", "text": f"Error: {exc}"}],
                        "isError": True,
                    },
                }

        return {
            "jsonrpc": "2.0",
            "id": msg_id,
            "error": {"code": -32601, "message": f"Method not found: {method}"},
        }

    def serve_streams(self, reader: IO[str], writer: IO[str]) -> None:
        for raw_line in reader:
            line = raw_line.strip()
            if not line:
                continue
            try:
                msg: dict[str, Any] = json.loads(line)
            except json.JSONDecodeError as exc:
                err_resp = {
                    "jsonrpc": "2.0",
                    "id": None,
                    "error": {"code": -32700, "message": f"Parse error: {exc}"},
                }
                writer.write(json.dumps(err_resp, separators=(",", ":")) + "\n")
                writer.flush()
                continue
            resp = self.handle_message(msg)
            if resp is not None:
                writer.write(json.dumps(resp, separators=(",", ":")) + "\n")
                writer.flush()

"""Pluggable USB HID transport & high-level client for Google dLight (0x55AA)."""

from __future__ import annotations

import json
import secrets
import time
from collections.abc import Callable
from typing import Protocol, Self

from .codec import (
    DEFAULT_HID_INTER_REPORT_DELAY_S,
    OPCODE_ACK,
    OPCODE_COMMIT_LUT,
    OPCODE_GET_INFO,
    OPCODE_GET_LUT,
    OPCODE_GET_STATE,
    OPCODE_JSON_OR_LOG,
    OPCODE_REBOOT_ESP32,
    OPCODE_SEND_JSON,
    OPCODE_SET_LUT,
    OPCODE_SET_STATE,
    DeviceInfoPayload,
    DLightFrame,
    FrameStreamDecoder,
    PwmLutEntry,
    build_frame,
    decode_usb_json_or_log,
    encode_pwm_lut_payload,
    encode_usb_json_payload,
    extract_hid_chunk_payload,
    pack_hid_output_reports,
    parse_device_info,
    parse_pwm_lut_payload,
    validate_hid_output_report_id,
)


class HIDBackend(Protocol):
    """Minimal transport seam allowing 100% deterministic in-memory unit tests."""

    disconnected: bool
    chunk_count: int

    def __enter__(self) -> Self: ...
    def __exit__(self, *_exc: object) -> None: ...
    def stop(self) -> None: ...
    def send_output_report(self, report_id: int, report_bytes: bytes) -> None: ...
    def poll_chunks(self, timeout_s: float) -> list[tuple[int, bytes]]: ...


class MockHIDBackend:
    """Deterministic in-memory USB HID simulator speaking 0x55AA frames."""

    def __init__(self) -> None:
        self.disconnected = False
        self.chunk_count = 0
        self._rx_chunks: list[tuple[int, bytes]] = []
        self._tx_decoder = FrameStreamDecoder()
        self._responder: Callable[[int, bytes, int], list[bytes]] | None = None

    def set_responder(self, fn: Callable[[int, bytes, int], list[bytes]]) -> None:
        self._responder = fn

    def enqueue_input_report(self, report_id: int, report_bytes: bytes) -> None:
        self.chunk_count += 1
        self._rx_chunks.append((report_id, extract_hid_chunk_payload(report_id, report_bytes)))

    def __enter__(self) -> Self:
        return self

    def __exit__(self, *_exc: object) -> None:
        return None

    def stop(self) -> None:
        self.disconnected = True

    def send_output_report(self, report_id: int, report_bytes: bytes) -> None:
        validate_hid_output_report_id(report_id)
        chunk = extract_hid_chunk_payload(report_id, report_bytes)
        for frame in self._tx_decoder.feed(chunk):
            if frame.crc_valid and self._responder is not None:
                for resp_frame in self._responder(frame.opcode, frame.payload, frame.seq):
                    for rid, rbytes in pack_hid_output_reports(resp_frame):
                        self.enqueue_input_report(rid, rbytes)

    def poll_chunks(self, timeout_s: float) -> list[tuple[int, bytes]]:
        _ = timeout_s
        out = list(self._rx_chunks)
        self._rx_chunks.clear()
        return out


class DLightUsbClient:
    """High-level correlated request/response + streaming USB client."""

    def __init__(
        self,
        backend: HIDBackend,
        *,
        on_chunk: Callable[[int, bytes], None] | None = None,
    ) -> None:
        self.backend = backend
        self.decoder = FrameStreamDecoder()
        self._on_chunk = on_chunk
        self._seq = 1
        self._cached_local_id: str | None = None
        self._pending_frames: list[DLightFrame] = []

    def send(self, opcode: int, payload: bytes = b"") -> int:
        seq = self._seq & 0xFF
        self._seq = (self._seq + 1) & 0xFF
        frame = build_frame(opcode=opcode, payload=payload, seq=seq)
        reports = pack_hid_output_reports(frame)
        for idx, (rid, rbytes) in enumerate(reports):
            if idx > 0 and not isinstance(self.backend, MockHIDBackend):
                time.sleep(DEFAULT_HID_INTER_REPORT_DELAY_S)
            self.backend.send_output_report(rid, rbytes)
        return seq

    def poll_frames(self, timeout_s: float) -> list[DLightFrame]:
        frames: list[DLightFrame] = []
        if self._pending_frames:
            frames.extend(self._pending_frames)
            self._pending_frames.clear()
        for rid, payload in self.backend.poll_chunks(timeout_s):
            if self._on_chunk is not None:
                self._on_chunk(rid, payload)
            frames.extend(self.decoder.feed(payload))
        return frames

    def request(
        self,
        opcode: int,
        payload: bytes = b"",
        *,
        expect_opcode: int,
        match_seq: bool = True,
        timeout_s: float = 1.0,
    ) -> DLightFrame:
        self.poll_frames(0.01)
        sent_seq = self.send(opcode, payload)
        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            batch = self.poll_frames(0.03)
            for idx, frame in enumerate(batch):
                if (
                    frame.opcode == expect_opcode
                    and frame.crc_valid
                    and (not match_seq or frame.seq == sent_seq)
                ):
                    if idx + 1 < len(batch):
                        self._pending_frames.extend(batch[idx + 1 :])
                    return frame
        raise TimeoutError(f"Timed out waiting for 0x{expect_opcode:04x} (seq=0x{sent_seq:02x})")

    def get_device_info(self) -> DeviceInfoPayload:
        frame = self.request(OPCODE_GET_INFO, expect_opcode=OPCODE_GET_INFO)
        info = parse_device_info(frame.payload)
        if info.local_device_id:
            self._cached_local_id = info.local_device_id
        return info

    def _resolve_local_id(self) -> str:
        if self._cached_local_id:
            return self._cached_local_id
        info = self.get_device_info()
        return info.local_device_id

    def send_esp32_json(
        self,
        command_type: str,
        *,
        extra: dict[str, object] | None = None,
        timeout_s: float = 2.0,
    ) -> dict[str, object]:
        """Tunnel a JSON command to the internal ESP32 over USB 0x0741 and await 0x0742 reply."""
        local_id = self._resolve_local_id()
        cmd_id = f"{int(time.time() * 1000)}_{secrets.token_hex(3)}"
        cmd: dict[str, object] = {
            "commandId": cmd_id,
            "deviceId": local_id,
            "commandType": command_type,
        }
        if extra:
            cmd.update(extra)

        self.poll_frames(0.01)
        self.send(OPCODE_SEND_JSON, encode_usb_json_payload(cmd))
        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            for frame in self.poll_frames(0.03):
                if frame.opcode != OPCODE_JSON_OR_LOG or not frame.crc_valid:
                    continue
                try:
                    parsed = json.loads(decode_usb_json_or_log(frame.payload))
                except (ValueError, json.JSONDecodeError):
                    continue
                if (
                    isinstance(parsed, dict)
                    and "status" in parsed
                    and parsed.get("commandId") == cmd_id
                ):
                    return parsed
        raise TimeoutError(f"Timed out waiting for ESP32 0x0742 response to {command_type}")

    def query_esp32_info(self) -> dict[str, object]:
        return self.send_esp32_json("QUERY_DEVICE_INFO", extra={"commands": []})

    def query_esp32_states(self) -> dict[str, object]:
        return self.send_esp32_json("QUERY_DEVICE_STATES", extra={"commands": []})

    def provision_wifi_usb(self, ssid: str, password: str) -> dict[str, object]:
        """Provision Wi-Fi credentials directly over USB 0x0741 (zero SoftAP reset needed)."""
        return self.send_esp32_json(
            "SSID_CONNECT",
            extra={"ssid": ssid, "password": password},
        )

    def trigger_usb_ota_update(
        self,
        url: str,
        *,
        sw_version: str | None = None,
    ) -> dict[str, object]:
        """Trigger Dual-OTA firmware download into inactive `ota_1` over USB 0x0741."""
        extra: dict[str, object] = {"url": url}
        if sw_version is not None:
            extra["swVersion"] = sw_version
        return self.send_esp32_json("UPDATE", extra=extra)

    def reboot_esp32(self, *, wait_for_ip_s: float = 0.0) -> str | None:
        """Reboot internal ESP32 via USB 0x0752 (`esp_restart()`); optionally await DHCP IP."""
        self.poll_frames(0.01)
        self.send(OPCODE_REBOOT_ESP32, b"")
        if wait_for_ip_s <= 0:
            return None
        prefix = "Connected with IP Address:"
        deadline = time.monotonic() + wait_for_ip_s
        while time.monotonic() < deadline:
            for frame in self.poll_frames(0.05):
                if frame.opcode == OPCODE_JSON_OR_LOG and frame.crc_valid:
                    try:
                        text = decode_usb_json_or_log(frame.payload)
                    except ValueError:
                        continue
                    if prefix in text:
                        return text.split(prefix, 1)[1].strip()
        return None

    def get_state(self) -> DLightFrame:
        return self.request(OPCODE_GET_STATE, expect_opcode=OPCODE_GET_STATE)

    def set_state(
        self,
        *,
        power: bool | None = None,
        brightness: int | None = None,
        color_temp_raw: int | None = None,
    ) -> DLightFrame:
        cur = self.get_state()
        if cur.power is None or cur.color_temp_raw is None or cur.brightness is None:
            raise RuntimeError("Unexpected 0x0711 state payload length")
        new_pwr = cur.power if power is None else power
        new_tmp = cur.color_temp_raw if color_temp_raw is None else max(0, min(100, color_temp_raw))
        new_bri = cur.brightness if brightness is None else max(0, min(100, brightness))
        payload = bytes([1 if new_pwr else 0, new_tmp, new_bri])
        self.request(OPCODE_SET_STATE, payload, expect_opcode=OPCODE_ACK)
        return self.get_state()

    def get_pwm_lut(self, table_id: int = 0) -> tuple[int, list[PwmLutEntry]]:
        frame = self.request(
            OPCODE_GET_LUT,
            bytes([table_id & 0xFF]),
            expect_opcode=OPCODE_GET_LUT,
            match_seq=False,
        )
        return parse_pwm_lut_payload(frame.payload)

    def set_pwm_lut(
        self,
        table_id: int,
        entries: list[PwmLutEntry],
        *,
        commit: bool = True,
    ) -> None:
        payload = encode_pwm_lut_payload(table_id=table_id, entries=entries)
        self.request(OPCODE_SET_LUT, payload, expect_opcode=OPCODE_ACK)
        if commit:
            self.request(OPCODE_COMMIT_LUT, b"", expect_opcode=OPCODE_ACK)

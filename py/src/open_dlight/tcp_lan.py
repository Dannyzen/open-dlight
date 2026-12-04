"""Stateless LAN TCP (:3333) wire codec preserving ADR-0001 invariants."""

from __future__ import annotations

import json
import secrets
import socket
import struct
import time
from collections.abc import Callable
from typing import Any

MAX_TCP_PAYLOAD_SIZE = 10 * 1024
DEFAULT_TCP_PORT = 3333
UDP_DISCOVERY_PORT = 9478
UDP_RESPONSE_PORT = 9487
UDP_DISCOVERY_PROBE = b"476f6f676c654e50455f457269635f5761796e65"
MDNS_SERVICE_TYPE = "_ged7._tcp.local."
GLAMP_INSTANCE_PREFIX = "GLAMP_"
STATUS_SUCCESS = "SUCCESS"
_SENSITIVE_KEYS = frozenset({"password", "ssid"})


def parse_mdns_instance_name(service_name: str) -> str:
    """Extract the SoftAP/instance suffix from `GLAMP_<id>._ged7._tcp.local.`."""
    instance = service_name.split(".", 1)[0]
    if instance.upper().startswith(GLAMP_INSTANCE_PREFIX):
        return instance[len(GLAMP_INSTANCE_PREFIX) :]
    return instance


def parse_mdns_txt_records(records: list[str]) -> dict[str, str]:
    """Parse `_ged7._tcp.local.` TXT key=value pairs (`HW`, `FW`, `MAC`, `Model`)."""
    raw_map: dict[str, str] = {}
    for entry in records:
        if "=" in entry:
            k, v = entry.split("=", 1)
            raw_map[k.strip()] = v.strip()
    mac_raw = raw_map.get("MAC", "")
    mac_fmt = (
        ":".join(mac_raw[i : i + 2] for i in range(0, 12, 2)) if len(mac_raw) == 12 else mac_raw
    )
    return {
        "hw_version": raw_map.get("HW", ""),
        "sw_version": raw_map.get("FW", ""),
        "mac_address": mac_fmt,
        "model": raw_map.get("Model", ""),
    }


def mask_sensitive_command(command: dict[str, Any]) -> dict[str, Any]:
    """Return a shallow copy with Wi-Fi credentials redacted for safe logging."""
    if not (_SENSITIVE_KEYS & command.keys()):
        return command
    return {k: ("********" if k in _SENSITIVE_KEYS else v) for k, v in command.items()}


def encode_tcp_command(command: dict[str, Any]) -> bytes:
    """Serialize a stock dLight TCP JSON request (unframed UTF-8 JSON)."""
    try:
        return json.dumps(command, separators=(",", ":")).encode("utf-8")
    except TypeError:
        raise TypeError(
            f"Failed to serialize TCP JSON command: {mask_sensitive_command(command)!r}"
        ) from None


def decode_tcp_response_frame(framed_bytes: bytes) -> dict[str, Any]:
    """Decode a 4-byte big-endian length-prefixed stock TCP JSON response."""
    if len(framed_bytes) < 4:
        raise ValueError(f"Expected >=4 header bytes, got {len(framed_bytes)}")
    (length,) = struct.unpack(">I", framed_bytes[:4])
    if length > MAX_TCP_PAYLOAD_SIZE:
        raise ValueError(f"Payload length {length} exceeds {MAX_TCP_PAYLOAD_SIZE}")
    if length == 0:
        return {"status": STATUS_SUCCESS}
    body = framed_bytes[4:]
    if len(body) != length:
        raise ValueError(f"Expected {length} payload bytes, got {len(body)}")
    parsed: dict[str, Any] = json.loads(body.decode("utf-8"))
    if parsed.get("status") != STATUS_SUCCESS:
        raise ValueError(f"Device returned non-SUCCESS status: {parsed.get('status')!r}")
    return parsed


class DLightLanClient:
    """Short-lived single-connection TCP (:3333) client with off-safe staging guard."""

    def __init__(
        self,
        host: str,
        device_id: str,
        *,
        port: int = DEFAULT_TCP_PORT,
        timeout_s: float = 4.0,
        transport: Callable[[bytes], bytes] | None = None,
    ) -> None:
        self.host = host
        self.device_id = device_id
        self.port = port
        self.timeout_s = timeout_s
        self._transport = transport

    def _socket_exchange(self, raw_request: bytes) -> bytes:
        with socket.create_connection((self.host, self.port), timeout=self.timeout_s) as sock:
            sock.sendall(raw_request)
            hdr = b""
            while len(hdr) < 4:
                chunk = sock.recv(4 - len(hdr))
                if not chunk:
                    raise ConnectionError("Socket closed before 4-byte response header")
                hdr += chunk
            (plen,) = struct.unpack(">I", hdr)
            if plen > MAX_TCP_PAYLOAD_SIZE:
                raise ValueError(f"Payload length {plen} exceeds {MAX_TCP_PAYLOAD_SIZE}")
            body = b""
            while len(body) < plen:
                chunk = sock.recv(plen - len(body))
                if not chunk:
                    raise ConnectionError("Socket closed mid-payload")
                body += chunk
            return hdr + body

    def send_command(
        self, command_type: str, *, commands: list[dict[str, Any]] | None = None
    ) -> dict[str, Any]:
        cmd_id = f"{int(time.time() * 1000)}_{secrets.token_hex(3)}"
        payload: dict[str, Any] = {
            "commandId": cmd_id,
            "deviceId": self.device_id,
            "commandType": command_type,
            "commands": [] if commands is None else commands,
        }
        raw_req = encode_tcp_command(payload)
        raw_resp = (
            self._transport(raw_req)
            if self._transport is not None
            else self._socket_exchange(raw_req)
        )
        parsed = decode_tcp_response_frame(raw_resp)
        resp_id = parsed.get("commandId")
        if resp_id is not None and resp_id != cmd_id:
            raise ValueError(f"Mismatched TCP response commandId: {resp_id!r} != {cmd_id!r}")
        return parsed

    def query_device_info(self) -> dict[str, Any]:
        return self.send_command("QUERY_DEVICE_INFO")

    def query_device_states(self) -> dict[str, Any]:
        return self.send_command("QUERY_DEVICE_STATES")

    def set_state(
        self,
        *,
        power: bool | None = None,
        brightness: int | None = None,
        color_temp_kelvin: int | None = None,
    ) -> dict[str, Any]:
        if power is None and (brightness is not None or color_temp_kelvin is not None):
            cur = self.query_device_states().get("states", {})
            if not cur.get("on", False):
                raise RuntimeError(
                    "Refusing off-state EXECUTE: stock TCP firmware turns lamp ON; "
                    "use USB 0x0710 or pass power=True"
                )
        items: list[dict[str, Any]] = []
        if power is not None:
            items.append({"on": power})
        if brightness is not None:
            items.append({"brightness": max(1, min(100, brightness))})
        if color_temp_kelvin is not None:
            items.append({"color": {"temperature": max(2600, min(6000, color_temp_kelvin))}})
        return self.send_command("EXECUTE", commands=items)

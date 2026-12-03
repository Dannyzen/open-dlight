"""Stateless LAN TCP (:3333) wire codec preserving ADR-0001 invariants."""

from __future__ import annotations

import json
import struct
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


def mask_sensitive_command(command: dict[str, Any]) -> dict[str, Any]:
    """Return a shallow copy with Wi-Fi credentials redacted for safe logging."""
    if not (_SENSITIVE_KEYS & command.keys()):
        return command
    return {k: ("********" if k in _SENSITIVE_KEYS else v) for k, v in command.items()}


def encode_tcp_command(command: dict[str, Any]) -> bytes:
    """Serialize a stock dLight TCP JSON request (unframed UTF-8 JSON)."""
    return json.dumps(command, separators=(",", ":")).encode("utf-8")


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

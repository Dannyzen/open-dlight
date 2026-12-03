"""Wire-format codec for the Google dLight 0x55AA USB HID byte-stream protocol."""

from __future__ import annotations

import json
import struct
from dataclasses import dataclass

VENDOR_ID = 0x18D1
PRODUCT_ID = 0x800B

SYNC_BYTE_0 = 0x55
SYNC_BYTE_1 = 0xAA

OPCODE_PING = 0x0700
OPCODE_GET_INFO = 0x0701
OPCODE_SET_STATE = 0x0710
OPCODE_GET_STATE = 0x0711
OPCODE_EVENT_STATE = 0x0712
OPCODE_SET_LUT = 0x0713
OPCODE_GET_LUT = 0x0714
OPCODE_COMMIT_LUT = 0x0715
OPCODE_GET_TOUCH_CONFIG = 0x0730
OPCODE_SEND_JSON = 0x0741
OPCODE_JSON_OR_LOG = 0x0742
OPCODE_START_TELEMETRY = 0x0750
OPCODE_EVENT_TELEMETRY = 0x0751
OPCODE_REBOOT_ESP32 = 0x0752
OPCODE_ACK = 0x07AC

# Megawin MG84FL54BD EasyPOD.LIB v1.04 hooks SET_REPORT(Feature, 0x40) to set
# ISPCR = SWBS | MISPF | SWRST (DFU ISP bootloader 0x0E6A:0x030B). Never send!
FORBIDDEN_DFU_REPORT_ID = 0x40
_SENSITIVE_JSON_KEYS = frozenset({"password", "ssid"})

MIN_TAIL_LEN = 5
MAX_TAIL_LEN = 1024
LUT_ENTRY_COUNT = 100
DEFAULT_HID_TX_CHUNK_SIZE = 16  # Prevents overflowing Megawin 8051 32B UART FIFO
DEFAULT_HID_INTER_REPORT_DELAY_S = 0.008  # Hardware-verified 0% byte loss on long JSON frames


@dataclass(frozen=True, slots=True)
class DLightFrame:
    """Decoded 0x55AA frame from the Google dLight HID stream."""

    raw: bytes
    opcode: int
    payload: bytes
    seq: int
    crc_received: int
    crc_computed: int
    power: bool | None = None
    color_temp_raw: int | None = None
    brightness: int | None = None

    @property
    def crc_valid(self) -> bool:
        return self.crc_received == self.crc_computed


@dataclass(frozen=True, slots=True)
class DeviceInfoPayload:
    """Parsed 0x0701 GET_DEVICE_INFO payload (`local_device_id` omitted from public dicts)."""

    header_hex: str
    model: str
    serial: str
    manufacturer: str
    device_id: str
    mac_address: str
    local_device_id: str = ""

    def to_public_dict(self) -> dict[str, str]:
        return {
            "header_hex": self.header_hex,
            "model": self.model,
            "serial": self.serial,
            "manufacturer": self.manufacturer,
            "device_id": self.device_id,
            "mac_address": self.mac_address,
        }


@dataclass(frozen=True, slots=True)
class PwmLutEntry:
    """Single 1..100% brightness step in the 16-bit Warm/Cool PWM lookup table."""

    warm_duty: int
    cool_duty: int


def crc16_xmodem(data: bytes | bytearray | memoryview) -> int:
    """Compute CRC-16/XMODEM (poly=0x1021, init=0x0000, big-endian, no reflection)."""
    crc = 0x0000
    for byte in data:
        crc ^= byte << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc


def validate_hid_output_report_id(report_id: int) -> None:
    """Fail closed on invalid HID Output Report IDs, specifically blocking 0x40 DFU reset."""
    if report_id == FORBIDDEN_DFU_REPORT_ID:
        raise ValueError(
            "Refusing HID Report ID 0x40 (triggers MG84FL54BD EasyPOD DFU ISP bootloader)"
        )
    if not 1 <= report_id <= 0x3F:
        raise ValueError(f"HID Output Report ID out of range 1..63: {report_id}")


def extract_hid_chunk_payload(report_id: int, raw: bytes) -> bytes:
    """Extract variable-length stream bytes from an HID Input Report (IDs 1..63)."""
    if not 1 <= report_id <= 0x3F:
        return b""
    if len(raw) >= 1 + report_id and raw[0] == report_id:
        return raw[1 : 1 + report_id]
    return raw[:report_id]


def build_frame(opcode: int, payload: bytes, seq: int) -> bytes:
    """Build a complete 0x55AA frame signed with big-endian CRC-16/XMODEM."""
    if not 0 <= opcode <= 0xFFFF:
        raise ValueError(f"opcode out of uint16 range: {opcode}")
    tail_len = 2 + len(payload) + 1 + 2
    if not MIN_TAIL_LEN <= tail_len <= MAX_TAIL_LEN:
        raise ValueError(f"tail_len {tail_len} out of valid range")
    body = (
        bytes([SYNC_BYTE_0, SYNC_BYTE_1])
        + tail_len.to_bytes(2, "big")
        + opcode.to_bytes(2, "big")
        + payload
        + bytes([seq & 0xFF])
    )
    crc = crc16_xmodem(body)
    return body + crc.to_bytes(2, "big")


def pack_hid_output_reports(
    frame: bytes,
    *,
    max_chunk_size: int = DEFAULT_HID_TX_CHUNK_SIZE,
) -> list[tuple[int, bytes]]:
    """Split an arbitrary-length frame into <=63B numbered HID Output Reports."""
    if not frame:
        raise ValueError("Cannot pack empty frame")
    step = max(1, min(0x3F, max_chunk_size))
    reports: list[tuple[int, bytes]] = []
    for offset in range(0, len(frame), step):
        chunk = frame[offset : offset + step]
        rid = len(chunk)
        reports.append((rid, bytes([rid]) + chunk))
    return reports


def parse_device_info(payload: bytes) -> DeviceInfoPayload:
    """Parse 67-byte 0x0701 GET_DEVICE_INFO payload while redacting token field."""
    if len(payload) < 8:
        raise ValueError(f"0x0701 payload too short ({len(payload)} bytes)")
    header_hex = payload[:7].hex(" ")
    idx = 7
    strings: list[str] = []
    while idx < len(payload) and len(strings) < 6:
        slen = payload[idx]
        idx += 1
        if idx + slen > len(payload):
            raise ValueError("Truncated length-prefixed string in 0x0701 payload")
        strings.append(payload[idx : idx + slen].decode("utf-8", errors="replace"))
        idx += slen
    if len(strings) < 6:
        raise ValueError(f"Expected 6 strings in 0x0701 payload, got {len(strings)}")

    raw_mac = strings[5]
    mac_fmt = (
        ":".join(raw_mac[i : i + 2] for i in range(0, 12, 2)) if len(raw_mac) == 12 else raw_mac
    )
    return DeviceInfoPayload(
        header_hex=header_hex,
        model=strings[0],
        serial=strings[1],
        manufacturer=strings[2],
        device_id=strings[3],
        mac_address=mac_fmt,
        local_device_id=strings[4],
    )


def encode_usb_json_payload(command: dict[str, object]) -> bytes:
    """Encode a JSON command dict for 0x0741 USB-to-ESP32 injection (`u16_be_len + utf8`)."""
    try:
        raw = json.dumps(command, separators=(",", ":")).encode("utf-8")
    except TypeError:
        safe = {k: ("********" if k in _SENSITIVE_JSON_KEYS else v) for k, v in command.items()}
        raise TypeError(f"Failed to serialize USB JSON command: {safe!r}") from None
    return len(raw).to_bytes(2, "big") + raw


def decode_usb_json_or_log(payload: bytes) -> str:
    """Decode a 2-byte length-prefixed 0x0742 ESP32 JSON reply or async log string."""
    if len(payload) < 2:
        raise ValueError(f"Truncated 0x0742 payload ({len(payload)} bytes)")
    declared = (payload[0] << 8) | payload[1]
    if len(payload) < 2 + declared:
        raise ValueError(
            f"Truncated 0x0742 body: declared {declared} bytes, got {len(payload) - 2}"
        )
    return payload[2 : 2 + declared].decode("utf-8", errors="replace")


def encode_pwm_lut_payload(table_id: int, entries: list[PwmLutEntry]) -> bytes:
    """Encode a 100-entry Warm/Cool 16-bit PWM LUT for 0x0713/0x0714."""
    if len(entries) != LUT_ENTRY_COUNT:
        raise ValueError(f"PWM LUT requires exactly 100 entries, got {len(entries)}")
    out = bytearray([table_id & 0xFF])
    for entry in entries:
        out.extend(struct.pack(">HH", entry.warm_duty & 0xFFFF, entry.cool_duty & 0xFFFF))
    return bytes(out)


def parse_pwm_lut_payload(payload: bytes) -> tuple[int, list[PwmLutEntry]]:
    """Decode a 401-byte 0x0714 PWM LUT response payload."""
    expected_len = 1 + LUT_ENTRY_COUNT * 4
    if len(payload) != expected_len:
        raise ValueError(f"Expected {expected_len} bytes for PWM LUT payload, got {len(payload)}")
    table_id = payload[0]
    entries = [
        PwmLutEntry(
            warm_duty=struct.unpack_from(">H", payload, 1 + i * 4)[0],
            cool_duty=struct.unpack_from(">H", payload, 3 + i * 4)[0],
        )
        for i in range(LUT_ENTRY_COUNT)
    ]
    return table_id, entries


class FrameStreamDecoder:
    """Stateful stream reassembler for 0x55AA-framed Google dLight packets."""

    def __init__(self) -> None:
        self._buf = bytearray()
        self.discarded_sync_bytes = 0

    def feed(self, chunk: bytes) -> list[DLightFrame]:
        if chunk:
            self._buf.extend(chunk)

        out: list[DLightFrame] = []
        while len(self._buf) >= 2:
            if self._buf[0] != SYNC_BYTE_0:
                del self._buf[0]
                self.discarded_sync_bytes += 1
                continue
            if self._buf[1] != SYNC_BYTE_1:
                del self._buf[0]
                self.discarded_sync_bytes += 1
                continue
            if len(self._buf) < 4:
                break

            tail_len = (self._buf[2] << 8) | self._buf[3]
            if not MIN_TAIL_LEN <= tail_len <= MAX_TAIL_LEN:
                del self._buf[:2]
                self.discarded_sync_bytes += 2
                continue

            total_len = 4 + tail_len
            if len(self._buf) < total_len:
                break

            raw_frame = bytes(self._buf[:total_len])
            del self._buf[:total_len]
            out.append(_parse_frame(raw_frame))

        return out


def _parse_frame(raw_frame: bytes) -> DLightFrame:
    opcode = (raw_frame[4] << 8) | raw_frame[5]
    payload = raw_frame[6:-3]
    seq = raw_frame[-3]
    crc_rx = (raw_frame[-2] << 8) | raw_frame[-1]
    crc_calc = crc16_xmodem(raw_frame[:-2])

    power: bool | None = None
    color_temp_raw: int | None = None
    brightness: int | None = None

    if opcode in (OPCODE_GET_STATE, OPCODE_EVENT_STATE) and len(payload) == 3:
        power = payload[0] != 0
        color_temp_raw = payload[1]
        brightness = payload[2]

    return DLightFrame(
        raw=raw_frame,
        opcode=opcode,
        payload=payload,
        seq=seq,
        crc_received=crc_rx,
        crc_computed=crc_calc,
        power=power,
        color_temp_raw=color_temp_raw,
        brightness=brightness,
    )

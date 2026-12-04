from __future__ import annotations

import pytest

from open_dlight.codec import (
    DEFAULT_HID_INTER_REPORT_DELAY_S,
    FORBIDDEN_DFU_REPORT_ID,
    OPCODE_ACK,
    OPCODE_EVENT_STATE,
    OPCODE_EVENT_TELEMETRY,
    OPCODE_GET_INFO,
    OPCODE_GET_STATE,
    OPCODE_JSON_OR_LOG,
    OPCODE_REBOOT_ESP32,
    OPCODE_SEND_JSON,
    OPCODE_SET_LUT,
    OPCODE_START_TELEMETRY,
    FrameStreamDecoder,
    PwmLutEntry,
    build_frame,
    crc16_xmodem,
    decode_usb_json_or_log,
    encode_pwm_lut_payload,
    encode_usb_json_payload,
    extract_hid_chunk_payload,
    pack_hid_output_reports,
    parse_device_info,
    parse_pwm_lut_payload,
    validate_hid_output_report_id,
)


def test_crc16_and_hardware_frame_roundtrip() -> None:
    raw = bytes.fromhex("55aa0008071201460d431f5d")
    assert crc16_xmodem(raw[:10]) == 0x1F5D
    rebuilt = build_frame(OPCODE_EVENT_STATE, bytes([0x01, 0x46, 0x0D]), seq=0x43)
    assert rebuilt == raw


def test_extract_hid_chunk_and_multi_report_packing() -> None:
    assert extract_hid_chunk_payload(0, b"\x00\x55") == b""
    assert extract_hid_chunk_payload(0x40, b"\x40" + b"\x00" * 7) == b""
    assert extract_hid_chunk_payload(1, b"\x01\x55") == b"\x55"
    assert extract_hid_chunk_payload(2, b"\xaa\xbb") == b"\xaa\xbb"

    # Default max_chunk_size=16 avoids overflowing the Megawin 8051's 32B UART FIFO:
    # 76-byte frame -> four 16B chunks + one 12B chunk (5 reports)
    big_frame = build_frame(OPCODE_GET_INFO, b"x" * 67, seq=0x05)
    assert len(big_frame) == 76
    reports = pack_hid_output_reports(big_frame)
    assert [rid for rid, _ in reports] == [16, 16, 16, 16, 12]
    reassembled = b"".join(extract_hid_chunk_payload(rid, buf) for rid, buf in reports)
    assert reassembled == big_frame

    # Explicit 63B chunking still supported when requested
    wide_reports = pack_hid_output_reports(big_frame, max_chunk_size=63)
    assert [rid for rid, _ in wide_reports] == [63, 13]


def test_stream_decoder_fragmentation_resync_and_bad_crc() -> None:
    decoder = FrameStreamDecoder()
    good1 = bytes.fromhex("55aa0008071201460d431f5d")
    good2 = bytes.fromhex("55aa00080711001e0f44") + crc16_xmodem(
        bytes.fromhex("55aa00080711001e0f44")
    ).to_bytes(2, "big")
    bad_crc = bytes.fromhex("55aa0008071201462249ffff")

    # Noise + false 0x55AA with invalid tail_len 0x0001 + split frames
    stream = b"\x99\x55\x00\x55\xaa\x00\x01" + good1 + good2 + bad_crc
    emitted = []
    for i in range(0, len(stream), 3):
        emitted.extend(decoder.feed(stream[i : i + 3]))

    assert decoder.discarded_sync_bytes == 7
    assert len(emitted) == 3
    assert emitted[0].crc_valid is True
    assert emitted[0].power is True
    assert emitted[0].color_temp_raw == 70
    assert emitted[0].brightness == 13

    assert emitted[1].opcode == OPCODE_GET_STATE
    assert emitted[1].power is False
    assert emitted[1].color_temp_raw == 30
    assert emitted[1].brightness == 15

    assert emitted[2].crc_valid is False


def test_device_info_parsing_and_secret_redaction() -> None:
    fields = [
        b"GLAMP001",
        b"GLSN00000001",
        b"Google",
        b"FAKEID01",
        b"FAKETOK1",
        b"001122334455",
    ]
    payload = bytes.fromhex("01013000650065") + b"".join(bytes([len(f)]) + f for f in fields)
    info = parse_device_info(payload)
    assert info.model == "GLAMP001"
    assert info.serial == "GLSN00000001"
    assert info.manufacturer == "Google"
    assert info.device_id == "FAKEID01"
    assert info.local_device_id == "FAKETOK1"
    assert info.mac_address == "00:11:22:33:44:55"
    dumped = str(info.to_public_dict())
    assert "FAKETOK1" not in dumped

    assert OPCODE_SEND_JSON == 0x0741
    assert OPCODE_JSON_OR_LOG == 0x0742
    assert OPCODE_START_TELEMETRY == 0x0750
    assert OPCODE_EVENT_TELEMETRY == 0x0751
    assert OPCODE_REBOOT_ESP32 == 0x0752
    assert FORBIDDEN_DFU_REPORT_ID == 0x40
    assert abs(DEFAULT_HID_INTER_REPORT_DELAY_S - 0.008) < 1e-9

    validate_hid_output_report_id(1)
    validate_hid_output_report_id(0x3F)
    with pytest.raises(ValueError, match="0x40"):
        validate_hid_output_report_id(FORBIDDEN_DFU_REPORT_ID)
    with pytest.raises(ValueError, match="out of range"):
        validate_hid_output_report_id(0)

    # Credential redaction on serialization failure (never leak Wi-Fi secrets in tracebacks)
    with pytest.raises(TypeError) as exc_info:
        encode_usb_json_payload(
            {"commandType": "SSID_CONNECT", "ssid": "MySecretNet", "password": object()}
        )
    assert "MySecretNet" not in str(exc_info.value)

    tunneled = encode_usb_json_payload({"commandType": "QUERY_DEVICE_INFO"})
    assert decode_usb_json_or_log(tunneled) == '{"commandType":"QUERY_DEVICE_INFO"}'
    with pytest.raises(ValueError, match="Truncated"):
        decode_usb_json_or_log(b"\x00\x10short")

    with pytest.raises(ValueError, match="too short"):
        parse_device_info(b"\x01\x02")
    with pytest.raises(ValueError, match="Truncated"):
        parse_device_info(bytes.fromhex("01013000650065") + b"\x20abc")
    with pytest.raises(ValueError, match="Expected 6"):
        parse_device_info(bytes.fromhex("01013000650065") + b"\x01a")


def test_pwm_lut_roundtrip_and_validation() -> None:
    entries = [PwmLutEntry(warm_duty=i * 4, cool_duty=i * 9) for i in range(100)]
    payload = encode_pwm_lut_payload(table_id=1, entries=entries)
    assert len(payload) == 401
    frame = build_frame(OPCODE_SET_LUT, payload, seq=0x10)
    decoded_frames = FrameStreamDecoder().feed(frame)
    assert len(decoded_frames) == 1
    assert decoded_frames[0].opcode == OPCODE_SET_LUT
    assert decoded_frames[0].crc_valid is True

    table_id, parsed = parse_pwm_lut_payload(decoded_frames[0].payload)
    assert table_id == 1
    assert parsed == entries

    with pytest.raises(ValueError, match="100 entries"):
        encode_pwm_lut_payload(table_id=0, entries=entries[:10])
    with pytest.raises(ValueError, match="401 bytes"):
        parse_pwm_lut_payload(b"\x01\x00\x00")


def test_ack_and_validation_errors() -> None:
    ack = FrameStreamDecoder().feed(build_frame(OPCODE_ACK, b"", seq=0x07))[0]
    assert ack.opcode == OPCODE_ACK
    assert ack.crc_valid is True

    with pytest.raises(ValueError, match="opcode"):
        build_frame(0x1FFFF, b"", seq=1)
    with pytest.raises(ValueError, match="empty"):
        pack_hid_output_reports(b"")

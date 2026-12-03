from __future__ import annotations

from pathlib import Path

import pytest

from open_dlight.codec import DeviceInfoPayload, PwmLutEntry
from open_dlight.dump_analyzer import (
    EspAppMetadata,
    EspPartition,
    extract_esp_app_metadata,
    parse_esp32_partition_table,
)
from open_dlight.installer import (
    EXPECTED_FLASH_SIZE_BYTES,
    BackupBundle,
    BackupVerificationError,
    InMemoryFlasherBackend,
    RepeatableInstaller,
    UsbOtaServer,
    capture_wifi_backup_and_confirm,
    classify_radio_sdk_from_http,
    validate_esp_idf_ota_image,
)


def _sample_info() -> DeviceInfoPayload:
    return DeviceInfoPayload(
        header_hex="01 01 30 00 65 00 65",
        model="GLAMP001",
        serial="GLSN00000001",
        manufacturer="Google",
        device_id="FAKEID01",
        mac_address="00:11:22:33:44:55",
    )


def _sample_lut() -> list[PwmLutEntry]:
    return [PwmLutEntry(warm_duty=i * 3, cool_duty=i * 5) for i in range(100)]


def test_fail_closed_refuses_install_when_backup_fails(tmp_path: Path) -> None:
    backend = InMemoryFlasherBackend(
        mac_address="00:11:22:33:44:55",
        initial_flash=b"\xff" * EXPECTED_FLASH_SIZE_BYTES,
        fail_read=True,
    )
    installer = RepeatableInstaller(backend)
    bundle_path = tmp_path / "unit.dlight-backup.tar.gz"

    with pytest.raises(BackupVerificationError):
        installer.backup_and_install(
            backup_path=bundle_path,
            partition_table_bytes=b"part",
            firmware_ota0_bytes=b"pigweed-fw",
            usb_info=_sample_info(),
            pwm_lut=_sample_lut(),
        )

    assert backend.erase_count == 0
    assert backend.write_calls == []


def test_backup_verify_install_and_lossless_factory_restore(tmp_path: Path) -> None:
    stock_image = (b"STOCK_GED7_HEADER_" + b"\xab" * 1006) * 4096
    stock_image = stock_image[:EXPECTED_FLASH_SIZE_BYTES]
    backend = InMemoryFlasherBackend(
        mac_address="00:11:22:33:44:55",
        initial_flash=stock_image,
    )
    installer = RepeatableInstaller(backend)
    bundle_path = tmp_path / "ged7.dlight-backup.tar.gz"

    manifest = installer.backup_and_install(
        backup_path=bundle_path,
        partition_table_bytes=b"PART_TABLE",
        firmware_ota0_bytes=b"PIGWEED_APP_IMAGE",
        usb_info=_sample_info(),
        pwm_lut=_sample_lut(),
    )
    assert bundle_path.is_file()
    assert manifest.flash_size_bytes == EXPECTED_FLASH_SIZE_BYTES
    assert len(backend.write_calls) == 2

    # Mutated flash is no longer equal to stock_image
    assert bytes(backend.flash) != stock_image

    # Refuses restore onto mismatched MAC unless forced
    wrong_mac_backend = InMemoryFlasherBackend(
        mac_address="AA:BB:CC:DD:EE:FF",
        initial_flash=b"\x00" * EXPECTED_FLASH_SIZE_BYTES,
    )
    with pytest.raises(BackupVerificationError, match="MAC mismatch"):
        RepeatableInstaller(wrong_mac_backend).restore_factory(bundle_path)
    assert wrong_mac_backend.write_calls == []

    # Restores exact 4 MiB stock image onto matching MAC
    installer.restore_factory(bundle_path)
    assert bytes(backend.flash) == stock_image


def test_corrupted_backup_bundle_rejected(tmp_path: Path) -> None:
    stock_image = b"\x5a" * EXPECTED_FLASH_SIZE_BYTES
    bundle_path = tmp_path / "tampered.dlight-backup.tar.gz"
    BackupBundle.create(
        bundle_path=bundle_path,
        flash_bytes=stock_image,
        mac_address="00:11:22:33:44:55",
        usb_info=_sample_info(),
        pwm_lut=_sample_lut(),
    )
    # Tamper with size expectation by passing wrong-length flash at creation
    with pytest.raises(BackupVerificationError, match="4194304"):
        BackupBundle.create(
            bundle_path=tmp_path / "short.tar.gz",
            flash_bytes=b"short",
            mac_address="00:11:22:33:44:55",
            usb_info=None,
            pwm_lut=None,
        )

    # Missing file, corrupt gzip, and tampered flash.bin SHA-256 must all fail closed
    with pytest.raises(BackupVerificationError, match="not found"):
        BackupBundle.verify_and_load(tmp_path / "missing.tar.gz")

    bad_gz = tmp_path / "corrupt.tar.gz"
    bad_gz.write_bytes(b"not-a-tarball")
    with pytest.raises(BackupVerificationError, match="Corrupt"):
        BackupBundle.verify_and_load(bad_gz)

    # Create bundle without optional usb_info/pwm_lut, then corrupt flash.bin inside tar
    minimal_path = tmp_path / "minimal.dlight-backup.tar.gz"
    manifest = BackupBundle.create(
        bundle_path=minimal_path,
        flash_bytes=stock_image,
        mac_address="00:11:22:33:44:55",
        usb_info=None,
        pwm_lut=None,
    )
    import io
    import json
    import tarfile

    sha_bad = tmp_path / "sha_mismatch.tar.gz"
    with tarfile.open(sha_bad, "w:gz") as tar:
        m_bytes = json.dumps(manifest.to_dict()).encode("utf-8")
        mi = tarfile.TarInfo("manifest.json")
        mi.size = len(m_bytes)
        tar.addfile(mi, io.BytesIO(m_bytes))

        flipped = b"\x00" + stock_image[1:]
        fi = tarfile.TarInfo("flash.bin")
        fi.size = len(flipped)
        tar.addfile(fi, io.BytesIO(flipped))

    with pytest.raises(BackupVerificationError, match="SHA-256 mismatch"):
        BackupBundle.verify_and_load(sha_bad)


def test_esp32_partition_table_analyzer() -> None:
    # Build synthetic ESP32 partition entry (0xAA 0x50 magic at offset 0x8000)
    entry = bytearray(32)
    entry[0:2] = b"\xaa\x50"  # ESP_PARTITION_MAGIC
    entry[2] = 0x00  # app
    entry[3] = 0x10  # ota_0
    entry[4:8] = (0x00020000).to_bytes(4, "little")
    entry[8:12] = (0x001E0000).to_bytes(4, "little")
    label = b"ota_0"
    entry[12 : 12 + len(label)] = label

    end_marker = b"\xff" * 32
    flash = bytearray(0x9000)
    flash[0x8000:0x8020] = entry
    flash[0x8020:0x8040] = end_marker

    parts = parse_esp32_partition_table(bytes(flash))
    assert parts == [
        EspPartition(
            label="ota_0",
            part_type=0x00,
            subtype=0x10,
            offset=0x20000,
            size=0x1E0000,
        )
    ]
    with pytest.raises(ValueError, match="smaller than partition offset"):
        parse_esp32_partition_table(b"tiny")

    # Build synthetic ESP-IDF esp_app_desc_t (magic 0xABCD5432 LE at app offset + 0x20)
    app_seg = bytearray(512)
    app_seg[0x20:0x24] = (0xABCD5432).to_bytes(4, "little")
    app_seg[0x30:0x36] = b"1.0.4\x00"
    app_seg[0x50:0x58] = b"ged7_fw\x00"
    app_seg[0x70:0x79] = b"08:00:00\x00"
    app_seg[0x80:0x8C] = b"Oct 12 2021\x00"
    app_seg[0x90:0x98] = b"v4.3.1\x00\x00"
    flash[0x9000:0x9200] = app_seg
    meta = extract_esp_app_metadata(bytes(flash))
    assert meta == EspAppMetadata(
        offset=0x9020,
        project_name="ged7_fw",
        version="1.0.4",
        idf_ver="v4.3.1",
        compile_date="Oct 12 2021",
        compile_time="08:00:00",
    )


def test_screwdriver_free_usb_ota_validation_and_http_probe() -> None:
    import http.client
    from urllib.parse import urlparse

    # Rejects empty / non-ESP-IDF magic (0xE9) or missing esp_app_desc_t
    with pytest.raises(BackupVerificationError, match="0xE9"):
        validate_esp_idf_ota_image(b"NOT_AN_ESP32_IMAGE")

    bad_desc = bytearray(256)
    bad_desc[0] = 0xE9
    with pytest.raises(BackupVerificationError, match="esp_app_desc_t"):
        validate_esp_idf_ota_image(bytes(bad_desc))

    valid_fw = bytearray(512)
    valid_fw[0] = 0xE9
    valid_fw[0x20:0x24] = (0xABCD5432).to_bytes(4, "little")
    valid_fw[0x30:0x36] = b"0.2.0\x00"
    valid_fw[0x50:0x5C] = b"open_dlight\x00"
    valid_fw[0x70:0x79] = b"09:00:00\x00"
    valid_fw[0x80:0x8C] = b"Dec 03 2026\x00"
    valid_fw[0x90:0x98] = b"v5.3.1\x00\x00"
    meta = validate_esp_idf_ota_image(bytes(valid_fw))
    assert meta.project_name == "open_dlight"

    # Probe-only server returns HTTP 404 with 0 bytes while recording client User-Agent
    with UsbOtaServer(firmware_bytes=None, advertise_host="127.0.0.1") as probe_srv:
        parsed = urlparse(probe_srv.ota_url)
        conn = http.client.HTTPConnection("127.0.0.1", parsed.port or 80, timeout=2.0)
        conn.request("GET", parsed.path, headers={"User-Agent": "ESP32 HTTP Client/1.0"})
        resp = conn.getresponse()
        assert resp.status == 404
        assert resp.read() == b""
        conn.close()
        assert len(probe_srv.requests_seen) == 1
        assert probe_srv.requests_seen[0].user_agent == "ESP32 HTTP Client/1.0"

    # Consent check fails closed if consent_acknowledged is False
    with pytest.raises(BackupVerificationError, match="consent"):
        UsbOtaServer(
            firmware_bytes=bytes(valid_fw),
            advertise_host="127.0.0.1",
            consent_acknowledged=False,
        )

    # Consented firmware server rejects non-ESP-IDF User-Agent (protects CviLux 50:D2:13 module
    # if radio SoC is non-Espressif) and serves exact bytes to ESP32 HTTP Client!
    assert classify_radio_sdk_from_http("ESP32 HTTP Client/1.0") == "esp-idf"
    assert classify_radio_sdk_from_http("lwIP/2.1 Ameba") == "realtek-ameba"
    assert classify_radio_sdk_from_http("") == "unknown"

    with UsbOtaServer(
        firmware_bytes=bytes(valid_fw),
        advertise_host="127.0.0.1",
        consent_acknowledged=True,
    ) as fw_srv:
        parsed_fw = urlparse(fw_srv.ota_url)
        conn_bad = http.client.HTTPConnection("127.0.0.1", parsed_fw.port or 80, timeout=2.0)
        conn_bad.request("GET", parsed_fw.path, headers={"User-Agent": "lwIP/2.1 Ameba"})
        resp_bad = conn_bad.getresponse()
        assert resp_bad.status == 403
        assert resp_bad.read() == b""
        conn_bad.close()

        conn_fw = http.client.HTTPConnection("127.0.0.1", parsed_fw.port or 80, timeout=2.0)
        conn_fw.request("GET", parsed_fw.path, headers={"User-Agent": "ESP32 HTTP Client/1.0"})
        resp_fw = conn_fw.getresponse()
        assert resp_fw.status == 200
        assert resp_fw.read() == bytes(valid_fw)
        conn_fw.close()


def test_wifi_backup_and_confirm_disarms_rollback_only_after_sha256_verify(
    tmp_path: Path,
) -> None:
    import http.server
    import json
    import socketserver
    import threading

    fake_flash = b"\xa5" * EXPECTED_FLASH_SIZE_BYTES
    confirmed = False

    class FakeEsp32Ota1Handler(http.server.BaseHTTPRequestHandler):
        def do_GET(self) -> None:
            if self.path == "/api/info":
                body = json.dumps(
                    {
                        "mac_address": "00:11:22:33:44:55",
                        "running_partition": "ota_1",
                        "pending_verify": True,
                    }
                ).encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return
            if self.path == "/api/flash.bin":
                self.send_response(200)
                self.send_header("Content-Type", "application/octet-stream")
                self.send_header("Content-Length", str(len(fake_flash)))
                self.end_headers()
                self.wfile.write(fake_flash)
                return
            self.send_response(404)
            self.end_headers()

        def do_POST(self) -> None:
            nonlocal confirmed
            if self.path == "/api/confirm":
                confirmed = True
                body = b'{"confirmed":true}'
                self.send_response(200)
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return
            self.send_response(404)
            self.end_headers()

        def log_message(self, _fmt: str, *_args: object) -> None:
            return

    with socketserver.TCPServer(("127.0.0.1", 0), FakeEsp32Ota1Handler) as srv:
        port = srv.server_address[1]
        threading.Thread(target=srv.serve_forever, daemon=True).start()
        out_bundle = tmp_path / "ota1_wifi.dlight-backup.tar.gz"
        manifest = capture_wifi_backup_and_confirm(
            host="127.0.0.1",
            port=port,
            bundle_path=out_bundle,
            usb_info=_sample_info(),
            pwm_lut=_sample_lut(),
        )
        from open_dlight.cli import main
        from open_dlight.codec import (
            OPCODE_ACK,
            OPCODE_GET_INFO,
            OPCODE_GET_LUT,
            build_frame,
            encode_pwm_lut_payload,
        )
        from open_dlight.usb_hid import MockHIDBackend

        mock_hid = MockHIDBackend()
        fields = [
            b"GLAMP001",
            b"GLSN00000001",
            b"Google",
            b"FAKEID01",
            b"FAKETOK1",
            b"001122334455",
        ]
        info_p = bytes.fromhex("01013000650065") + b"".join(bytes([len(f)]) + f for f in fields)
        lut_p = encode_pwm_lut_payload(1, _sample_lut())
        mock_hid.set_responder(
            lambda op, _pl, sq: (
                [build_frame(OPCODE_GET_INFO, info_p, sq)]
                if op == OPCODE_GET_INFO
                else [build_frame(OPCODE_ACK, b"", sq), build_frame(OPCODE_GET_LUT, lut_p, 1)]
                if op == OPCODE_GET_LUT
                else []
            )
        )

        cli_bundle = tmp_path / "cli_wifi.dlight-backup.tar.gz"
        assert (
            main(
                [
                    "wifi-backup",
                    "--host",
                    "127.0.0.1",
                    "--port",
                    str(port),
                    "--output",
                    str(cli_bundle),
                ],
                hid_backend=mock_hid,
            )
            == 0
        )
        srv.shutdown()

    assert confirmed is True
    assert manifest.flash_size_bytes == EXPECTED_FLASH_SIZE_BYTES
    re_manifest, re_bytes = BackupBundle.verify_and_load(out_bundle)
    assert re_manifest.mac_address == "00:11:22:33:44:55"
    assert re_bytes == fake_flash

    # Verify fail-closed error handling if /api/info returns non-200
    class FailInfoHandler(http.server.BaseHTTPRequestHandler):
        def do_GET(self) -> None:
            self.send_response(503)
            self.end_headers()

        def log_message(self, _fmt: str, *_args: object) -> None:
            return

    with socketserver.TCPServer(("127.0.0.1", 0), FailInfoHandler) as bad_srv:
        bport = bad_srv.server_address[1]
        threading.Thread(target=bad_srv.serve_forever, daemon=True).start()
        with pytest.raises(BackupVerificationError, match="HTTP 503"):
            capture_wifi_backup_and_confirm(
                host="127.0.0.1",
                port=bport,
                bundle_path=tmp_path / "never.tar.gz",
            )
        bad_srv.shutdown()

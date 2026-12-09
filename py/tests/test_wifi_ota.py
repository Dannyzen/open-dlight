"""TDD unit tests for cable-free wireless OTA (`POST /api/ota` and `TCP :3333 UPDATE`)."""

from __future__ import annotations

import http.client
import json
import socket
import struct
import threading
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path
from urllib.parse import urlparse

import pytest

from open_dlight.cli import main as cli_main
from open_dlight.installer import (
    EXPECTED_FLASH_SIZE_BYTES,
    BackupBundle,
    BackupVerificationError,
    extract_factory_device_id,
    probe_tcp3333_ota_reachability,
    push_wifi_ota_http,
    push_wifi_ota_tcp3333,
)


def _make_valid_esp32_app(size: int = 70_000) -> bytes:
    buf = bytearray(size)
    buf[0] = 0xE9
    buf[1] = 1
    struct.pack_into("<II", buf, 24, 0x3F400020, 256)
    struct.pack_into("<II", buf, 32, 0xABCD5432, 1)
    buf[48:60] = b"0.3.0\x00\x00\x00\x00\x00\x00\x00"
    buf[80:96] = b"open_dlight\x00\x00\x00\x00\x00"
    buf[112:120] = b"01:00:00"
    buf[128:140] = b"Dec  4 2026\x00"
    buf[144:152] = b"v5.3.2\x00\x00"
    return bytes(buf)


def _make_fake_flash_with_gl_did(did: str = "FAKEDID9") -> bytearray:
    flash = bytearray(b"\xff" * EXPECTED_FLASH_SIZE_BYTES)
    page_base = 0x340000
    # Valid NVS page header (active state 0xFFFFFFFE)
    struct.pack_into("<I", flash, page_base, 0xFFFFFFFE)
    # Bitmap at +32: entry 0 (NS) = Written (0b10), entry 1 (GL_DID hdr) = Written (0b10),
    # entry 2 (GL_DID data) = Written (0b10) -> 0b0010_1010 = 0x2A
    flash[page_base + 32] = 0x2A
    # Entry 0 (+64): namespace "google_cfg" -> id=1
    flash[page_base + 64] = 0x00
    flash[page_base + 65] = 0x01
    flash[page_base + 66] = 0x01
    flash[page_base + 72 : page_base + 83] = b"google_cfg\x00"
    flash[page_base + 88] = 0x01
    # Entry 1 (+96): blob data (0x42), span=2, key="GL_DID\0", size=len(did)
    did_bytes = did.encode("ascii")
    flash[page_base + 96] = 0x01
    flash[page_base + 97] = 0x42
    flash[page_base + 98] = 0x02
    flash[page_base + 104 : page_base + 111] = b"GL_DID\x00"
    struct.pack_into("<H", flash, page_base + 120, len(did_bytes))
    # Entry 2 (+128): raw payload bytes
    flash[page_base + 128 : page_base + 128 + len(did_bytes)] = did_bytes
    return flash


def test_extract_factory_device_id_from_bundle_and_raw(tmp_path: Path) -> None:
    flash = bytes(_make_fake_flash_with_gl_did("TESTDID7"))
    raw_path = tmp_path / "flash.bin"
    raw_path.write_bytes(flash)
    assert extract_factory_device_id(raw_path) == "TESTDID7"

    bundle = tmp_path / "unit.dlight-backup.tar.gz"
    BackupBundle.create(
        bundle_path=bundle,
        flash_bytes=flash,
        mac_address="00:11:22:33:44:55",
        usb_info=None,
        pwm_lut=None,
    )
    assert extract_factory_device_id(bundle) == "TESTDID7"


def test_push_wifi_ota_http_fail_closed_and_cli(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    valid_fw = _make_valid_esp32_app()
    fw_path = tmp_path / "open_dlight_ged7.bin"
    fw_path.write_bytes(valid_fw)

    with pytest.raises(PermissionError, match="consent"):
        push_wifi_ota_http("127.0.0.1", valid_fw, consent_acknowledged=False)

    with pytest.raises(BackupVerificationError, match="0xE9"):
        push_wifi_ota_http("127.0.0.1", b"\x00" * 70_000, consent_acknowledged=True)

    seen_paths: list[str] = []

    class OtaHandler(BaseHTTPRequestHandler):
        def log_message(self, _fmt: str, *_args: object) -> None:
            return

        def do_POST(self) -> None:
            seen_paths.append(self.path)
            ln = int(self.headers.get("Content-Length", "0"))
            body = self.rfile.read(ln)
            assert len(body) == len(valid_fw)
            if "allow_overwrite_ota0=1" not in self.path:
                raw = json.dumps({"error": "ota_0 protected"}).encode("utf-8")
                self.send_response(409)
            else:
                raw = json.dumps(
                    {"ota_staged": True, "target_partition": "ota_0", "bytes_written": ln}
                ).encode("utf-8")
                self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(raw)))
            self.end_headers()
            self.wfile.write(raw)

    httpd = HTTPServer(("127.0.0.1", 0), OtaHandler)
    port = httpd.server_address[1]
    threading.Thread(target=httpd.serve_forever, daemon=True).start()
    try:
        with pytest.raises(RuntimeError, match="409"):
            push_wifi_ota_http("127.0.0.1", valid_fw, port=port, consent_acknowledged=True)

        rc = cli_main(
            [
                "wifi-ota",
                "--host",
                "127.0.0.1",
                "--port",
                str(port),
                "--firmware",
                str(fw_path),
                "--allow-overwrite-ota0",
                "--i-accept-ota-risk",
            ]
        )
        assert rc == 0
        out = json.loads(capsys.readouterr().out)
        assert out["ota_staged"] is True
        assert any("allow_overwrite_ota0=1" in p for p in seen_paths)
    finally:
        httpd.shutdown()
        httpd.server_close()


def test_push_wifi_ota_tcp3333_pull_flow(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    valid_fw = _make_valid_esp32_app()
    fw_path = tmp_path / "app.bin"
    fw_path.write_bytes(valid_fw)

    flash = bytes(_make_fake_flash_with_gl_did("FAKEDID9"))
    bundle = tmp_path / "bak.dlight-backup.tar.gz"
    BackupBundle.create(
        bundle_path=bundle,
        flash_bytes=flash,
        mac_address="00:11:22:33:44:55",
        usb_info=None,
        pwm_lut=None,
    )

    fetched_sizes: list[int] = []
    srv_sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv_sock.bind(("127.0.0.1", 0))
    srv_sock.listen(2)
    tcp_port = srv_sock.getsockname()[1]

    def fake_lamp_tcp3333() -> None:
        conn, _ = srv_sock.accept()
        with conn:
            req = json.loads(conn.recv(2048).decode("utf-8"))
            assert req["deviceId"] == "FAKEDID9"
            assert req["commandType"] == "UPDATE"
            url = req["url"]
            reply = json.dumps(
                {"commandId": req["commandId"], "status": "SUCCESS", "swVersion": "3.0.4"}
            ).encode("utf-8")
            conn.sendall(struct.pack(">I", len(reply)) + reply)

            parsed_url = urlparse(url)
            hc = http.client.HTTPConnection(
                parsed_url.hostname or "127.0.0.1", parsed_url.port or 80, timeout=3.0
            )
            try:
                hc.request("GET", parsed_url.path, headers={"User-Agent": "ESP32 HTTP Client/1.0"})
                fetched_sizes.append(len(hc.getresponse().read()))
            finally:
                hc.close()

    t = threading.Thread(target=fake_lamp_tcp3333, daemon=True)
    t.start()
    try:
        rc = cli_main(
            [
                "wifi-ota",
                "--host",
                "127.0.0.1",
                "--via-tcp-3333",
                "--port",
                str(tcp_port),
                "--advertise-host",
                "127.0.0.1",
                "--backup-bundle",
                str(bundle),
                "--firmware",
                str(fw_path),
                "--wait-s",
                "0.3",
                "--i-accept-ota-risk",
            ]
        )
        assert rc == 0
        out = json.loads(capsys.readouterr().out)
        assert out["lan_ack"]["status"] == "SUCCESS"
        assert fetched_sizes == [len(valid_fw)]
    finally:
        srv_sock.close()
        t.join(timeout=2.0)

    with pytest.raises(PermissionError, match="consent"):
        push_wifi_ota_tcp3333(
            "127.0.0.1",
            valid_fw,
            advertise_host="127.0.0.1",
            device_id="FAKEDID9",
            consent_acknowledged=False,
        )


def test_probe_tcp3333_ota_reachability_detects_vlan_isolation() -> None:
    srv_sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv_sock.bind(("127.0.0.1", 0))
    srv_sock.listen(2)
    tcp_port = srv_sock.getsockname()[1]

    def isolated_lamp() -> None:
        conn, _ = srv_sock.accept()
        with conn:
            req = json.loads(conn.recv(2048).decode("utf-8"))
            reply = json.dumps(
                {"commandId": req["commandId"], "status": "SUCCESS", "swVersion": "3.0.4"}
            ).encode("utf-8")
            conn.sendall(struct.pack(">I", len(reply)) + reply)
            # Simulate unilateral IoT VLAN isolation: lamp ACKs :3333 but cannot connect back!

    t = threading.Thread(target=isolated_lamp, daemon=True)
    t.start()
    try:
        reachable = probe_tcp3333_ota_reachability(
            "127.0.0.1",
            advertise_host="127.0.0.1",
            device_id="FAKEDID9",
            port=tcp_port,
            timeout_s=0.3,
        )
        assert reachable is False

        t2 = threading.Thread(target=isolated_lamp, daemon=True)
        t2.start()
        with pytest.raises(RuntimeError, match="never connected back"):
            push_wifi_ota_tcp3333(
                "127.0.0.1",
                _make_valid_esp32_app(),
                advertise_host="127.0.0.1",
                device_id="FAKEDID9",
                port=tcp_port,
                wait_s=0.2,
                consent_acknowledged=True,
            )
        t2.join(timeout=2.0)
    finally:
        srv_sock.close()
        t.join(timeout=2.0)

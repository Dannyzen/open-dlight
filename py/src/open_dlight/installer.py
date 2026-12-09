"""Fail-closed backup-before-flash installer & factory recovery for Google dLight."""

from __future__ import annotations

import hashlib
import http.client
import http.server
import io
import json
import secrets
import socketserver
import struct
import tarfile
import threading
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Protocol, Self

from .codec import DeviceInfoPayload, PwmLutEntry
from .dump_analyzer import EspAppMetadata, extract_esp_app_metadata
from .tcp_lan import DLightLanClient, decode_tcp_response_frame, encode_tcp_command

EXPECTED_FLASH_SIZE_BYTES = 4 * 1024 * 1024  # 4 MiB (0x400000)
OFFSET_PARTITION_TABLE = 0x00008000
OFFSET_OTA0_APP = 0x00020000
ESP_IMAGE_MAGIC_BYTE = 0xE9


class BackupVerificationError(RuntimeError):
    """Raised when a backup readback or verification check fails (aborts flash)."""


@dataclass(frozen=True, slots=True)
class BackupManifest:
    """Cryptographic manifest stored inside `.dlight-backup.tar.gz`."""

    created_epoch_s: float
    mac_address: str
    flash_size_bytes: int
    flash_sha256: str
    model: str | None
    serial: str | None
    device_id: str | None

    def to_dict(self) -> dict[str, object]:
        return {
            "created_epoch_s": self.created_epoch_s,
            "mac_address": self.mac_address,
            "flash_size_bytes": self.flash_size_bytes,
            "flash_sha256": self.flash_sha256,
            "model": self.model,
            "serial": self.serial,
            "device_id": self.device_id,
        }


class FlasherBackend(Protocol):
    """Pluggable ESP32 ROM bootloader interface (esptool or in-memory simulator)."""

    def read_mac(self) -> str: ...
    def read_flash(self, offset: int, size: int) -> bytes: ...
    def write_flash_regions(self, regions: list[tuple[int, bytes]]) -> None: ...


class InMemoryFlasherBackend:
    """Deterministic simulated 4 MiB ESP32 SPI flash chip for unit tests."""

    def __init__(
        self,
        *,
        mac_address: str,
        initial_flash: bytes,
        fail_read: bool = False,
    ) -> None:
        self._mac = mac_address
        self.flash = bytearray(initial_flash)
        self._fail_read = fail_read
        self.erase_count = 0
        self.write_calls: list[tuple[int, int]] = []

    def read_mac(self) -> str:
        return self._mac

    def read_flash(self, offset: int, size: int) -> bytes:
        if self._fail_read:
            raise OSError("Simulated UART timeout during flash readback")
        return bytes(self.flash[offset : offset + size])

    def write_flash_regions(self, regions: list[tuple[int, bytes]]) -> None:
        for offset, data in regions:
            self.flash[offset : offset + len(data)] = data
            self.write_calls.append((offset, len(data)))


def _add_tar_bytes(tar: tarfile.TarFile, name: str, data: bytes) -> None:
    info = tarfile.TarInfo(name=name)
    info.size = len(data)
    info.mtime = int(time.time())
    tar.addfile(info, io.BytesIO(data))


class BackupBundle:
    """Creates and re-verifies portable `.dlight-backup.tar.gz` factory archives."""

    @staticmethod
    def create(
        *,
        bundle_path: Path,
        flash_bytes: bytes,
        mac_address: str,
        usb_info: DeviceInfoPayload | None,
        pwm_lut: list[PwmLutEntry] | None,
    ) -> BackupManifest:
        if len(flash_bytes) != EXPECTED_FLASH_SIZE_BYTES:
            raise BackupVerificationError(
                f"Expected {EXPECTED_FLASH_SIZE_BYTES}-byte flash image, got {len(flash_bytes)}"
            )
        digest = hashlib.sha256(flash_bytes).hexdigest()
        manifest = BackupManifest(
            created_epoch_s=time.time(),
            mac_address=mac_address.upper(),
            flash_size_bytes=len(flash_bytes),
            flash_sha256=digest,
            model=usb_info.model if usb_info else None,
            serial=usb_info.serial if usb_info else None,
            device_id=usb_info.device_id if usb_info else None,
        )

        bundle_path.parent.mkdir(parents=True, exist_ok=True)
        with tarfile.open(bundle_path, mode="w:gz") as tar:
            _add_tar_bytes(
                tar,
                "manifest.json",
                json.dumps(manifest.to_dict(), indent=2).encode("utf-8"),
            )
            _add_tar_bytes(tar, "flash.bin", flash_bytes)
            if usb_info is not None:
                _add_tar_bytes(
                    tar,
                    "usb_info.json",
                    json.dumps(usb_info.to_public_dict(), indent=2).encode("utf-8"),
                )
            if pwm_lut is not None:
                lut_json = [{"warm_duty": e.warm_duty, "cool_duty": e.cool_duty} for e in pwm_lut]
                _add_tar_bytes(tar, "lut.json", json.dumps(lut_json, indent=2).encode("utf-8"))

        # Fail-closed invariant: re-open from disk and verify SHA-256 before returning
        verified_manifest, _ = BackupBundle.verify_and_load(bundle_path)
        return verified_manifest

    @staticmethod
    def verify_and_load(bundle_path: Path) -> tuple[BackupManifest, bytes]:
        if not bundle_path.is_file():
            raise BackupVerificationError(f"Backup archive not found: {bundle_path}")
        try:
            with tarfile.open(bundle_path, mode="r:gz") as tar:
                manifest_f = tar.extractfile("manifest.json")
                flash_f = tar.extractfile("flash.bin")
                if manifest_f is None or flash_f is None:
                    raise BackupVerificationError("Archive missing manifest.json or flash.bin")
                raw_manifest = json.loads(manifest_f.read().decode("utf-8"))
                flash_bytes = flash_f.read()
        except (tarfile.TarError, OSError, json.JSONDecodeError) as exc:
            raise BackupVerificationError(f"Corrupt backup bundle: {exc}") from exc

        if len(flash_bytes) != EXPECTED_FLASH_SIZE_BYTES:
            raise BackupVerificationError(
                f"Invalid flash.bin length {len(flash_bytes)} != {EXPECTED_FLASH_SIZE_BYTES}"
            )
        actual_sha = hashlib.sha256(flash_bytes).hexdigest()
        expected_sha = str(raw_manifest.get("flash_sha256", ""))
        if actual_sha != expected_sha:
            raise BackupVerificationError(
                f"SHA-256 mismatch: expected {expected_sha}, got {actual_sha}"
            )

        manifest = BackupManifest(
            created_epoch_s=float(raw_manifest["created_epoch_s"]),
            mac_address=str(raw_manifest["mac_address"]).upper(),
            flash_size_bytes=int(raw_manifest["flash_size_bytes"]),
            flash_sha256=expected_sha,
            model=raw_manifest.get("model"),
            serial=raw_manifest.get("serial"),
            device_id=raw_manifest.get("device_id"),
        )
        return manifest, flash_bytes


class RepeatableInstaller:
    """Enforces backup-first Pigweed installation and lossless factory restore."""

    def __init__(self, backend: FlasherBackend) -> None:
        self._backend = backend

    def backup_and_install(
        self,
        *,
        backup_path: Path,
        partition_table_bytes: bytes,
        firmware_ota0_bytes: bytes,
        usb_info: DeviceInfoPayload | None = None,
        pwm_lut: list[PwmLutEntry] | None = None,
    ) -> BackupManifest:
        mac = self._backend.read_mac().upper()
        try:
            raw_flash = self._backend.read_flash(0, EXPECTED_FLASH_SIZE_BYTES)
        except OSError as exc:
            raise BackupVerificationError(
                f"Aborted before erase/write: failed reading 4 MiB flash ({exc})"
            ) from exc

        manifest = BackupBundle.create(
            bundle_path=backup_path,
            flash_bytes=raw_flash,
            mac_address=mac,
            usb_info=usb_info,
            pwm_lut=pwm_lut,
        )

        # Only reached after on-disk SHA-256 verification succeeds!
        self._backend.write_flash_regions(
            [
                (OFFSET_PARTITION_TABLE, partition_table_bytes),
                (OFFSET_OTA0_APP, firmware_ota0_bytes),
            ]
        )
        return manifest

    def restore_factory(
        self,
        backup_path: Path,
        *,
        force_mac_mismatch: bool = False,
    ) -> BackupManifest:
        manifest, flash_bytes = BackupBundle.verify_and_load(backup_path)
        live_mac = self._backend.read_mac().upper()
        if not force_mac_mismatch and live_mac != manifest.mac_address:
            raise BackupVerificationError(
                f"MAC mismatch: backup belongs to {manifest.mac_address}, "
                f"attached ESP32 is {live_mac}"
            )
        self._backend.write_flash_regions([(0x00000000, flash_bytes)])
        return manifest


def validate_esp_idf_ota_image(image_bytes: bytes) -> EspAppMetadata:
    """Validate ESP-IDF app header (0xE9 magic + esp_app_desc_t) before serving OTA."""
    if not image_bytes or image_bytes[0] != ESP_IMAGE_MAGIC_BYTE:
        raise BackupVerificationError("Invalid ESP32 OTA binary: missing 0xE9 image magic byte")
    meta = extract_esp_app_metadata(image_bytes)
    if meta is None:
        raise BackupVerificationError("Invalid ESP32 OTA binary: missing esp_app_desc_t descriptor")
    return meta


@dataclass(frozen=True, slots=True)
class OtaHttpRequestRecord:
    """Recorded incoming HTTP request from the lamp's radio OTA client."""

    client_ip: str
    path: str
    user_agent: str
    detected_radio_sdk: str


def classify_radio_sdk_from_http(user_agent: str) -> str:
    """Identify the Wi-Fi module RTOS/SDK from its outbound HTTP OTA User-Agent."""
    ua = user_agent.lower()
    if "esp32 http client" in ua or "esp-idf" in ua:
        return "esp-idf"
    if "ameba" in ua or "lwip" in ua or "rtl87" in ua:
        return "realtek-ameba"
    return "unknown"


class _ReusableTcpServer(socketserver.TCPServer):
    allow_reuse_address = True


class UsbOtaServer:
    """Local HTTP server for zero-byte 404 reachability probes or consented Dual-OTA."""

    def __init__(
        self,
        *,
        firmware_bytes: bytes | None,
        advertise_host: str,
        bind_host: str | None = None,
        bind_port: int = 0,
        consent_acknowledged: bool = False,
    ) -> None:
        if firmware_bytes is not None:
            if not consent_acknowledged:
                raise BackupVerificationError(
                    "Refusing to stage live OTA binary without explicit user consent"
                )
            self.app_metadata: EspAppMetadata | None = validate_esp_idf_ota_image(firmware_bytes)
        else:
            self.app_metadata = None

        self._firmware = firmware_bytes
        self._advertise_host = advertise_host
        self._bind_host = bind_host if bind_host is not None else advertise_host
        self._bind_port = bind_port
        self.requests_seen: list[OtaHttpRequestRecord] = []
        self._httpd: _ReusableTcpServer | None = None
        self._thread: threading.Thread | None = None

    @property
    def ota_url(self) -> str:
        if self._httpd is None:
            raise RuntimeError("UsbOtaServer is not running")
        port = int(self._httpd.server_address[1])
        suffix = "probe-404.bin" if self._firmware is None else "open_dlight_ota.bin"
        return f"http://{self._advertise_host}:{port}/{suffix}"

    def __enter__(self) -> Self:
        records = self.requests_seen
        fw = self._firmware

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_GET(self) -> None:
                ua = str(self.headers.get("User-Agent", ""))
                sdk = classify_radio_sdk_from_http(ua)
                records.append(
                    OtaHttpRequestRecord(
                        client_ip=str(self.client_address[0]),
                        path=self.path,
                        user_agent=ua,
                        detected_radio_sdk=sdk,
                    )
                )
                if fw is None:
                    self.send_response(404, "Not Found")
                    self.send_header("Content-Length", "0")
                    self.send_header("Connection", "close")
                    self.end_headers()
                    return
                if sdk != "esp-idf":
                    # Fail closed: never stream an 0xE9 ESP-IDF image to a non-ESP-IDF radio SoC!
                    self.send_response(403, "Forbidden Radio SDK")
                    self.send_header("Content-Length", "0")
                    self.send_header("Connection", "close")
                    self.end_headers()
                    return
                self.send_response(200, "OK")
                self.send_header("Content-Type", "application/octet-stream")
                self.send_header("Content-Length", str(len(fw)))
                self.send_header("Connection", "close")
                self.end_headers()
                self.wfile.write(fw)

            def log_message(self, _format: str, *_args: object) -> None:
                return

        self._httpd = _ReusableTcpServer((self._bind_host, self._bind_port), Handler)
        self._thread = threading.Thread(target=self._httpd.serve_forever, daemon=True)
        self._thread.start()
        return self

    def __exit__(self, *_exc: object) -> None:
        if self._httpd is not None:
            self._httpd.shutdown()
            self._httpd.server_close()
            self._httpd = None


def capture_wifi_backup_and_confirm(
    *,
    host: str,
    port: int = 3380,
    bundle_path: Path,
    usb_info: DeviceInfoPayload | None = None,
    pwm_lut: list[PwmLutEntry] | None = None,
    rollback_after_backup: bool = False,
    timeout_s: float = 20.0,
) -> BackupManifest:
    """Download 4 MiB flash from `ota_1`, verify SHA-256 on disk, then confirm or rollback."""
    conn = http.client.HTTPConnection(host, port, timeout=timeout_s)
    try:
        conn.request("GET", "/api/info")
        info_resp = conn.getresponse()
        if info_resp.status != 200:
            raise BackupVerificationError(f"GET /api/info failed with HTTP {info_resp.status}")
        info_obj = json.loads(info_resp.read().decode("utf-8"))
        mac_address = str(info_obj.get("mac_address", ""))
    finally:
        conn.close()

    conn_bin = http.client.HTTPConnection(host, port, timeout=timeout_s)
    try:
        conn_bin.request("GET", "/api/flash.bin")
        bin_resp = conn_bin.getresponse()
        if bin_resp.status != 200:
            raise BackupVerificationError(f"GET /api/flash.bin failed with HTTP {bin_resp.status}")
        flash_bytes = bin_resp.read()
    finally:
        conn_bin.close()

    # Fail-closed invariant: verify 4 MiB length & SHA-256 archive BEFORE confirming/rolling back!
    manifest = BackupBundle.create(
        bundle_path=bundle_path,
        flash_bytes=flash_bytes,
        mac_address=mac_address,
        usb_info=usb_info,
        pwm_lut=pwm_lut,
    )

    post_path = "/api/rollback" if rollback_after_backup else "/api/confirm"
    conn_post = http.client.HTTPConnection(host, port, timeout=timeout_s)
    try:
        conn_post.request("POST", post_path)
        post_resp = conn_post.getresponse()
        _ = post_resp.read()
        if post_resp.status != 200:
            raise BackupVerificationError(
                f"Backup saved, but POST {post_path} returned HTTP {post_resp.status}"
            )
    finally:
        conn_post.close()

    return manifest


def extract_factory_device_id(backup_or_flash_path: Path) -> str:
    """Read `GL_DID` (`deviceId` token) from `factory_nvs` (`0x340000`) in a backup or raw image."""
    p = Path(backup_or_flash_path)
    if p.name.endswith((".tar.gz", ".tgz")):
        _, flash_bytes = BackupBundle.verify_and_load(p)
    else:
        flash_bytes = p.read_bytes()
    if len(flash_bytes) < 0x346000:
        raise ValueError(f"Image too small ({len(flash_bytes)}B) to contain factory_nvs @ 0x340000")

    part_bytes = flash_bytes[0x340000:0x346000]
    for page_off in range(0, len(part_bytes), 4096):
        page = part_bytes[page_off : page_off + 4096]
        if len(page) < 4096 or page[:4] not in (b"\xfe\xff\xff\xff", b"\xfc\xff\xff\xff"):
            continue
        bitmap = page[32:64]
        i = 0
        while i < 126:
            state = (bitmap[i // 4] >> ((i % 4) * 2)) & 0x3
            ent = page[64 + i * 32 : 64 + (i + 1) * 32]
            span = max(1, ent[2])
            if state == 0x2 and ent[0] != 0 and ent[1] in (0x21, 0x41, 0x42):
                key = ent[8:24].split(b"\x00", 1)[0].decode("ascii", errors="replace")
                if key == "GL_DID":
                    dlen = struct.unpack_from("<H", ent, 24)[0]
                    raw_val = page[64 + (i + 1) * 32 : 64 + (i + span) * 32][:dlen]
                    return raw_val.rstrip(b"\x00").decode("utf-8", errors="replace")
            i += span
    raise ValueError("GL_DID entry not found in factory_nvs (0x340000)")


def push_wifi_ota_http(
    host: str,
    firmware_bytes: bytes,
    *,
    port: int = 3380,
    allow_overwrite_ota0: bool = False,
    consent_acknowledged: bool = False,
    timeout_s: float = 30.0,
) -> dict[str, Any]:
    """Stream an `0xE9` ESP-IDF firmware binary directly to `POST /api/ota` over Wi-Fi."""
    if not consent_acknowledged:
        raise PermissionError(
            "Explicit user consent required before flashing wireless OTA (--i-accept-ota-risk)"
        )
    if len(firmware_bytes) < 65536:
        raise ValueError("Invalid ESP32 app image: requires >=64 KiB")
    _ = validate_esp_idf_ota_image(firmware_bytes)

    path = "/api/ota?allow_overwrite_ota0=1" if allow_overwrite_ota0 else "/api/ota"
    conn = http.client.HTTPConnection(host, port, timeout=timeout_s)
    try:
        conn.request(
            "POST",
            path,
            body=firmware_bytes,
            headers={
                "Content-Type": "application/octet-stream",
                "Content-Length": str(len(firmware_bytes)),
            },
        )
        resp = conn.getresponse()
        raw = resp.read().decode("utf-8", errors="replace")
        if resp.status >= 400:
            raise RuntimeError(f"POST {path} failed with HTTP {resp.status}: {raw}")
        parsed: dict[str, Any] = json.loads(raw)
        return parsed
    finally:
        conn.close()


def probe_tcp3333_ota_reachability(
    host: str,
    *,
    advertise_host: str,
    device_id: str,
    port: int = 3333,
    timeout_s: float = 3.0,
) -> bool:
    """Verify via a zero-write HTTP 404 callback probe that `host` reaches `advertise_host`."""
    with UsbOtaServer(firmware_bytes=None, advertise_host=advertise_host) as srv:
        lan = DLightLanClient(host, device_id, port=port)
        cmd_id = f"{int(time.time() * 1000)}_{secrets.token_hex(3)}"
        raw_req = encode_tcp_command(
            {
                "commandId": cmd_id,
                "deviceId": device_id,
                "commandType": "UPDATE",
                "url": srv.ota_url,
                "commands": [],
            }
        )
        _ = decode_tcp_response_frame(lan._socket_exchange(raw_req))
        deadline = time.monotonic() + max(0.1, timeout_s)
        while time.monotonic() < deadline and not srv.requests_seen:
            time.sleep(0.05)
        return len(srv.requests_seen) > 0


def push_wifi_ota_tcp3333(
    host: str,
    firmware_bytes: bytes,
    *,
    advertise_host: str,
    device_id: str,
    port: int = 3333,
    wait_s: float = 15.0,
    consent_acknowledged: bool = False,
) -> dict[str, Any]:
    """Cable-free wireless Dual-OTA via TCP `:3333` `UPDATE` (writes `ota_1`, preserves `ota_0`)."""
    if not consent_acknowledged:
        raise PermissionError(
            "Explicit user consent required before serving wireless OTA (--i-accept-ota-risk)"
        )
    if len(firmware_bytes) < 65536:
        raise ValueError("Invalid ESP32 app image: requires >=64 KiB")
    _ = validate_esp_idf_ota_image(firmware_bytes)

    with UsbOtaServer(
        firmware_bytes=firmware_bytes,
        advertise_host=advertise_host,
        consent_acknowledged=True,
    ) as srv:
        lan = DLightLanClient(host, device_id, port=port)
        cmd_id = f"{int(time.time() * 1000)}_{secrets.token_hex(3)}"
        raw_req = encode_tcp_command(
            {
                "commandId": cmd_id,
                "deviceId": device_id,
                "commandType": "UPDATE",
                "url": srv.ota_url,
                "commands": [],
            }
        )
        ack = dict(decode_tcp_response_frame(lan._socket_exchange(raw_req)))
        ack.pop("deviceId", None)
        time.sleep(max(0.0, wait_s))
        hits = [
            {
                "client_ip": r.client_ip,
                "path": r.path,
                "user_agent": r.user_agent,
                "detected_radio_sdk": r.detected_radio_sdk,
            }
            for r in srv.requests_seen
        ]
        ota_url = srv.ota_url
    if not hits:
        raise RuntimeError(
            f"Lamp at {host} ACKed TCP :3333 UPDATE but never connected back to {ota_url} "
            "(check IoT VLAN isolation or host firewall)"
        )
    return {"lan_ack": ack, "ota_http_hits": hits}

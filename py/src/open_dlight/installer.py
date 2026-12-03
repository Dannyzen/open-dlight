"""Fail-closed backup-before-flash installer & factory recovery for Google dLight."""

from __future__ import annotations

import hashlib
import io
import json
import tarfile
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Protocol

from .codec import DeviceInfoPayload, PwmLutEntry

EXPECTED_FLASH_SIZE_BYTES = 4 * 1024 * 1024  # 4 MiB (0x400000)
OFFSET_PARTITION_TABLE = 0x00008000
OFFSET_OTA0_APP = 0x00020000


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

"""Cross-platform USB HID backends (Linux hidraw, hidapi for Windows/Linux/macOS, OS factory)."""

from __future__ import annotations

import importlib
import os
import select
import sys
import time
from collections.abc import Callable
from pathlib import Path
from typing import Any, Self

from .codec import PRODUCT_ID, VENDOR_ID, extract_hid_chunk_payload, validate_hid_output_report_id
from .usb_hid import HIDBackend

LINUX_UDEV_RULE_HINT = (
    'SUBSYSTEM=="hidraw", ATTRS{idVendor}=="18d1", ATTRS{idProduct}=="800b", MODE="0666"'
)


def discover_linux_hidraw_path(
    *,
    sysfs_root: Path = Path("/sys/class/hidraw"),
    dev_root: Path = Path("/dev"),
) -> Path:
    """Locate `/dev/hidrawN` matching Google dLight (`0x18d1:0x800b`) via Linux sysfs."""
    expected_vid = f"{VENDOR_ID:08X}"
    expected_pid = f"{PRODUCT_ID:08X}"

    if sysfs_root.is_dir():
        for entry in sorted(sysfs_root.iterdir(), key=lambda p: p.name):
            uevent = entry / "device" / "uevent"
            if not uevent.is_file():
                continue
            for line in uevent.read_text(encoding="utf-8", errors="replace").splitlines():
                if not line.startswith("HID_ID="):
                    continue
                parts = line.split("=", 1)[1].strip().upper().split(":")
                if len(parts) == 3 and parts[1] == expected_vid and parts[2] == expected_pid:
                    candidate = dev_root / entry.name
                    if candidate.exists():
                        return candidate

    raise FileNotFoundError("Google dLight (0x18d1:0x800b) not found on USB.")


def _default_linux_open(path: Path) -> int:
    flags = os.O_RDWR | getattr(os, "O_NONBLOCK", 0)
    return os.open(str(path), flags)  # pragma: no cover


def _default_linux_poll_read(fd: int, timeout_s: float) -> bytes | None:  # pragma: no cover
    ready, _, _ = select.select([fd], [], [], max(0.0, timeout_s))
    if not ready:
        return None
    return os.read(fd, 65)


class LinuxHidrawBackend:
    """Zero-dependency Linux `/dev/hidraw*` backend for Google dLight (`0x18d1:0x800b`)."""

    def __init__(
        self,
        *,
        device_path: Path | None = None,
        open_fn: Callable[[Path], int] = _default_linux_open,
        close_fn: Callable[[int], None] = os.close,
        write_fn: Callable[[int, bytes], int] = os.write,
        poll_read_fn: Callable[[int, float], bytes | None] = _default_linux_poll_read,
    ) -> None:
        self._device_path = device_path
        self._open_fn = open_fn
        self._close_fn = close_fn
        self._write_fn = write_fn
        self._poll_read_fn = poll_read_fn
        self._fd: int | None = None
        self.disconnected = False
        self.chunk_count = 0

    def __enter__(self) -> Self:
        target = self._device_path or discover_linux_hidraw_path()
        try:
            self._fd = self._open_fn(target)
        except PermissionError as exc:
            raise PermissionError(
                f"Permission denied opening {target}. Add a Linux udev rule:\n"
                f"  echo '{LINUX_UDEV_RULE_HINT}' |\n"
                f"    sudo tee /etc/udev/rules.d/99-open-dlight.rules\n"
                f"  sudo udevadm control --reload-rules && sudo udevadm trigger"
            ) from exc
        self.disconnected = False
        return self

    def __exit__(self, *_exc: object) -> None:
        if self._fd is not None:
            self._close_fn(self._fd)
            self._fd = None

    def stop(self) -> None:
        self.disconnected = True

    def send_output_report(self, report_id: int, report_bytes: bytes) -> None:
        validate_hid_output_report_id(report_id)
        if self._fd is None:
            raise RuntimeError("Linux hidraw device is not open")
        self._write_fn(self._fd, report_bytes)

    def poll_chunks(self, timeout_s: float) -> list[tuple[int, bytes]]:
        if self._fd is None or self.disconnected:
            return []
        deadline = time.monotonic() + max(0.0, timeout_s)
        out: list[tuple[int, bytes]] = []
        first = True
        while first or time.monotonic() < deadline:
            first = False
            rem = max(0.0, deadline - time.monotonic())
            raw = self._poll_read_fn(self._fd, rem if not out else 0.0)
            if not raw:
                break
            rid = raw[0]
            self.chunk_count += 1
            out.append((rid, extract_hid_chunk_payload(rid, raw)))
        return out


class HidapiBackend:
    """Cross-platform `hidapi` backend (`uv sync --extra usb`) for Windows, Linux, and macOS."""

    def __init__(self, *, hid_module: Any = None) -> None:
        self._hid_mod = hid_module
        self._dev: Any = None
        self.disconnected = False
        self.chunk_count = 0

    def __enter__(self) -> Self:
        mod = self._hid_mod if self._hid_mod is not None else importlib.import_module("hid")
        dev = mod.device()
        try:
            dev.open(VENDOR_ID, PRODUCT_ID)
        except OSError as exc:
            raise FileNotFoundError("Google dLight (0x18d1:0x800b) not found on USB.") from exc
        self._dev = dev
        self.disconnected = False
        return self

    def __exit__(self, *_exc: object) -> None:
        if self._dev is not None:
            self._dev.close()
            self._dev = None

    def stop(self) -> None:
        self.disconnected = True

    def send_output_report(self, report_id: int, report_bytes: bytes) -> None:
        validate_hid_output_report_id(report_id)
        if self._dev is None:
            raise RuntimeError("hidapi device is not open")
        self._dev.write(report_bytes)

    def poll_chunks(self, timeout_s: float) -> list[tuple[int, bytes]]:
        if self._dev is None or self.disconnected:
            return []
        timeout_ms = max(1, int(timeout_s * 1000))
        out: list[tuple[int, bytes]] = []
        raw_list = self._dev.read(65, timeout_ms)
        while raw_list:
            raw = bytes(raw_list)
            rid = raw[0]
            self.chunk_count += 1
            out.append((rid, extract_hid_chunk_payload(rid, raw)))
            raw_list = self._dev.read(65, 0)
        return out


def create_default_hid_backend(
    *,
    platform_name: str | None = None,
    mac_factory: Callable[[], HIDBackend] | None = None,
    hid_module_override: Any = None,
) -> HIDBackend:
    """Select USB HID backend for macOS (`IOKit`), Linux (`hidraw`), or Windows (`hidapi`)."""
    plat = (platform_name or sys.platform).lower()
    if plat == "darwin":
        if mac_factory is not None:
            return mac_factory()
        from ._macos_iokit import MacIOKitHIDBackend  # pragma: no cover

        return MacIOKitHIDBackend()  # pragma: no cover

    if plat.startswith("linux"):
        return LinuxHidrawBackend()

    # Windows (`win32`) and other platforms use optional `hidapi` (`uv sync --extra usb`)
    if hid_module_override is False:
        raise RuntimeError(
            f"Direct USB HID on {plat} requires hidapi (`uv sync --extra usb`), "
            "or control the lamp over Wi-Fi (`--host <lamp-ip>`) or Chrome WebHID Studio."
        )
    if hid_module_override is not None:
        return HidapiBackend(hid_module=hid_module_override)
    try:
        mod = importlib.import_module("hid")
    except ModuleNotFoundError as exc:  # pragma: no cover
        raise RuntimeError(
            f"Direct USB HID on {plat} requires hidapi (`uv sync --extra usb`), "
            "or control the lamp over Wi-Fi (`--host <lamp-ip>`) or Chrome WebHID Studio."
        ) from exc
    return HidapiBackend(hid_module=mod)  # pragma: no cover

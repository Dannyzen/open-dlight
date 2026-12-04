"""TDD unit tests for Linux hidraw, Windows/cross-platform hidapi, and OS backend selection."""

from __future__ import annotations

from pathlib import Path

import pytest

from open_dlight._cross_platform_hid import (
    HidapiBackend,
    LinuxHidrawBackend,
    create_default_hid_backend,
    discover_linux_hidraw_path,
)
from open_dlight.codec import (
    OPCODE_ACK,
    OPCODE_GET_STATE,
    OPCODE_SET_STATE,
    build_frame,
    pack_hid_output_reports,
)
from open_dlight.usb_hid import DLightUsbClient


def test_discover_linux_hidraw_path_matches_ged7_vid_pid(tmp_path: Path) -> None:
    sysfs = tmp_path / "sys_hidraw"
    devfs = tmp_path / "dev"
    devfs.mkdir()

    # hidraw0 = unrelated keyboard
    h0 = sysfs / "hidraw0" / "device"
    h0.mkdir(parents=True)
    (h0 / "uevent").write_text(
        "DRIVER=hid-generic\nHID_ID=0003:0000046D:0000C52B\n", encoding="utf-8"
    )
    (devfs / "hidraw0").write_bytes(b"")

    # hidraw2 = Google dLight (0x18d1:0x800b)
    h2 = sysfs / "hidraw2" / "device"
    h2.mkdir(parents=True)
    (h2 / "uevent").write_text(
        "DRIVER=hid-generic\nHID_ID=0003:000018d1:0000800b\nHID_NAME=Google_Lamp\n",
        encoding="utf-8",
    )
    target_dev = devfs / "hidraw2"
    target_dev.write_bytes(b"")

    assert discover_linux_hidraw_path(sysfs_root=sysfs, dev_root=devfs) == target_dev

    # Missing device raises FileNotFoundError
    empty_sysfs = tmp_path / "empty_sys"
    empty_sysfs.mkdir()
    with pytest.raises(FileNotFoundError, match="0x18d1:0x800b"):
        discover_linux_hidraw_path(sysfs_root=empty_sysfs, dev_root=devfs)


def test_linux_hidraw_backend_roundtrip_and_udev_hint(tmp_path: Path) -> None:
    dev_node = tmp_path / "hidraw2"
    dev_node.write_bytes(b"")
    rx_queue: list[bytes] = []
    closed_fds: list[int] = []

    def fake_open(_path: Path) -> int:
        return 42

    def fake_close(fd: int) -> None:
        closed_fds.append(fd)

    def fake_write(_fd: int, data: bytes) -> int:
        # Decode 0x55AA request report(s) and queue response report(s)
        rid = data[0]
        body = data[1 : 1 + rid]
        opcode = (body[4] << 8) | body[5]
        seq = body[-3]
        if opcode == OPCODE_GET_STATE:
            resp = build_frame(OPCODE_GET_STATE, bytes([1, 40, 75]), seq=seq)
        elif opcode == OPCODE_SET_STATE:
            resp = build_frame(OPCODE_ACK, b"", seq=seq)
        else:
            return len(data)
        for out_rid, out_bytes in pack_hid_output_reports(resp):
            _ = out_rid
            rx_queue.append(out_bytes)
        return len(data)

    def fake_poll_read(_fd: int, _timeout_s: float) -> bytes | None:
        if not rx_queue:
            return None
        return rx_queue.pop(0)

    backend = LinuxHidrawBackend(
        device_path=dev_node,
        open_fn=fake_open,
        close_fn=fake_close,
        write_fn=fake_write,
        poll_read_fn=fake_poll_read,
    )
    with backend as active:
        client = DLightUsbClient(active)
        st = client.get_state()
        assert st.power is True
        assert st.brightness == 75
        updated = client.set_state(power=True, brightness=80, color_temp_raw=50)
        assert updated.power is True
        with pytest.raises(ValueError, match="0x40"):
            active.send_output_report(0x40, b"\x40\x00")
        active.stop()
        assert active.disconnected is True
    assert closed_fds == [42]

    # PermissionError on Linux surfaces actionable udev rule guidance
    def deny_open(_path: Path) -> int:
        raise PermissionError(13, "Permission denied")

    denied = LinuxHidrawBackend(device_path=dev_node, open_fn=deny_open)
    with pytest.raises(PermissionError, match="udev"):
        denied.__enter__()


def test_hidapi_backend_roundtrip_and_platform_factory() -> None:
    rx_reports: list[list[int]] = []

    class FakeHidDevice:
        def __init__(self) -> None:
            self.opened = False
            self.closed = False

        def open(self, vid: int, pid: int) -> None:
            assert (vid, pid) == (0x18D1, 0x800B)
            self.opened = True

        def close(self) -> None:
            self.closed = True

        def write(self, data: bytes) -> int:
            rid = data[0]
            chunk = data[1 : 1 + rid]
            opcode = (chunk[4] << 8) | chunk[5]
            seq = chunk[-3]
            if opcode == OPCODE_GET_STATE:
                resp = build_frame(OPCODE_GET_STATE, bytes([0, 60, 35]), seq=seq)
                for _, rbytes in pack_hid_output_reports(resp):
                    rx_reports.append(list(rbytes))
            return len(data)

        def read(self, _max_len: int, _timeout_ms: int) -> list[int]:
            if not rx_reports:
                return []
            return rx_reports.pop(0)

    class FakeHidModule:
        @staticmethod
        def device() -> FakeHidDevice:
            return FakeHidDevice()

    hb = HidapiBackend(hid_module=FakeHidModule)
    with hb as active:
        client = DLightUsbClient(active)
        st = client.get_state()
        assert st.power is False
        assert st.brightness == 35
        active.stop()
        assert active.disconnected is True

    # Verify OS factory routing on Linux, Windows (with & without hidapi), and macOS
    linux_b = create_default_hid_backend(platform_name="linux")
    assert isinstance(linux_b, LinuxHidrawBackend)

    win_b = create_default_hid_backend(platform_name="win32", hid_module_override=FakeHidModule)
    assert isinstance(win_b, HidapiBackend)

    with pytest.raises(RuntimeError, match="uv sync --extra usb"):
        create_default_hid_backend(platform_name="win32", hid_module_override=False)

    mac_factory_b = create_default_hid_backend(
        platform_name="darwin",
        mac_factory=lambda: hb,
    )
    assert mac_factory_b is hb

    # Closed-state guards on both backends + hidapi open OSError -> FileNotFoundError
    closed_lin = LinuxHidrawBackend(device_path=Path("/dev/null"))
    assert closed_lin.poll_chunks(0.01) == []
    with pytest.raises(RuntimeError, match="not open"):
        closed_lin.send_output_report(1, b"\x01\x00")

    closed_hid = HidapiBackend(hid_module=FakeHidModule)
    assert closed_hid.poll_chunks(0.01) == []
    with pytest.raises(RuntimeError, match="not open"):
        closed_hid.send_output_report(1, b"\x01\x00")

    class MissingHidModule:
        @staticmethod
        def device() -> object:
            class BadDev:
                def open(self, _v: int, _p: int) -> None:
                    raise OSError("not found")

            return BadDev()

    with pytest.raises(FileNotFoundError, match="0x18d1:0x800b"):
        HidapiBackend(hid_module=MissingHidModule).__enter__()

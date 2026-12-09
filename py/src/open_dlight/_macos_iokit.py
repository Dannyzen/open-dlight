"""macOS IOKit.framework ctypes HID backend for Google dLight (0x18d1:0x800b)."""

from __future__ import annotations

import ctypes
from ctypes import (
    POINTER,
    byref,
    c_bool,
    c_char_p,
    c_double,
    c_int,
    c_int32,
    c_long,
    c_uint8,
    c_uint32,
    c_void_p,
)
from typing import Self

from .codec import PRODUCT_ID, VENDOR_ID, extract_hid_chunk_payload, validate_hid_output_report_id

K_CF_STRING_ENCODING_UTF8 = 0x08000100
K_CF_NUMBER_SINT32_TYPE = 3
K_IOHID_OPTIONS_TYPE_NONE = 0
K_IOHID_REPORT_TYPE_OUTPUT = 1


class MacIOKitHIDBackend:
    """Zero-dependency macOS IOKit HID backend opening 0x18d1:0x800b in shared mode."""

    def __init__(self) -> None:
        self._iokit = ctypes.cdll.LoadLibrary("/System/Library/Frameworks/IOKit.framework/IOKit")
        self._cf = ctypes.cdll.LoadLibrary(
            "/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation"
        )
        self._bind()
        self.disconnected = False
        self.chunk_count = 0
        self._chunks: list[tuple[int, bytes]] = []
        self._report_buf = (c_uint8 * 65)()
        self._mgr: int | c_void_p | None = None
        self._dev: int | c_void_p | None = None
        self._run_loop: int | c_void_p | None = None
        self._report_cb_ref: object = None
        self._remove_cb_ref: object = None

    def _bind(self) -> None:
        cf = self._cf
        iokit = self._iokit
        cf.CFStringCreateWithCString.argtypes = [c_void_p, c_char_p, c_uint32]
        cf.CFStringCreateWithCString.restype = c_void_p
        cf.CFNumberCreate.argtypes = [c_void_p, c_long, c_void_p]
        cf.CFNumberCreate.restype = c_void_p
        cf.CFDictionaryCreate.argtypes = [
            c_void_p,
            POINTER(c_void_p),
            POINTER(c_void_p),
            c_long,
            c_void_p,
            c_void_p,
        ]
        cf.CFDictionaryCreate.restype = c_void_p
        cf.CFSetGetCount.argtypes = [c_void_p]
        cf.CFSetGetCount.restype = c_long
        cf.CFSetGetValues.argtypes = [c_void_p, POINTER(c_void_p)]
        cf.CFSetGetValues.restype = None
        cf.CFRunLoopGetCurrent.argtypes = []
        cf.CFRunLoopGetCurrent.restype = c_void_p
        cf.CFRunLoopRunInMode.argtypes = [c_void_p, c_double, c_bool]
        cf.CFRunLoopRunInMode.restype = c_int32
        cf.CFRunLoopStop.argtypes = [c_void_p]
        cf.CFRunLoopStop.restype = None
        cf.CFRelease.argtypes = [c_void_p]
        cf.CFRelease.restype = None

        self._key_cb = c_void_p.in_dll(cf, "kCFTypeDictionaryKeyCallBacks")
        self._val_cb = c_void_p.in_dll(cf, "kCFTypeDictionaryValueCallBacks")
        self._default_mode = c_void_p.in_dll(cf, "kCFRunLoopDefaultMode")

        self._ReportCallback = ctypes.CFUNCTYPE(
            None,
            c_void_p,
            c_int32,
            c_void_p,
            c_int,
            c_uint32,
            c_void_p,
            c_long,
        )
        self._DeviceCallback = ctypes.CFUNCTYPE(None, c_void_p, c_int32, c_void_p, c_void_p)

        iokit.IOHIDManagerCreate.argtypes = [c_void_p, c_uint32]
        iokit.IOHIDManagerCreate.restype = c_void_p
        iokit.IOHIDManagerSetDeviceMatching.argtypes = [c_void_p, c_void_p]
        iokit.IOHIDManagerSetDeviceMatching.restype = None
        iokit.IOHIDManagerScheduleWithRunLoop.argtypes = [c_void_p, c_void_p, c_void_p]
        iokit.IOHIDManagerScheduleWithRunLoop.restype = None
        iokit.IOHIDManagerUnscheduleFromRunLoop.argtypes = [c_void_p, c_void_p, c_void_p]
        iokit.IOHIDManagerUnscheduleFromRunLoop.restype = None
        iokit.IOHIDManagerRegisterDeviceRemovalCallback.argtypes = [
            c_void_p,
            self._DeviceCallback,
            c_void_p,
        ]
        iokit.IOHIDManagerRegisterDeviceRemovalCallback.restype = None
        iokit.IOHIDManagerOpen.argtypes = [c_void_p, c_uint32]
        iokit.IOHIDManagerOpen.restype = c_int32
        iokit.IOHIDManagerClose.argtypes = [c_void_p, c_uint32]
        iokit.IOHIDManagerClose.restype = c_int32
        iokit.IOHIDManagerCopyDevices.argtypes = [c_void_p]
        iokit.IOHIDManagerCopyDevices.restype = c_void_p
        iokit.IOHIDDeviceRegisterInputReportCallback.argtypes = [
            c_void_p,
            POINTER(c_uint8),
            c_long,
            self._ReportCallback,
            c_void_p,
        ]
        iokit.IOHIDDeviceRegisterInputReportCallback.restype = None
        iokit.IOHIDDeviceSetReport.argtypes = [
            c_void_p,
            c_int,
            c_long,
            POINTER(c_uint8),
            c_long,
        ]
        iokit.IOHIDDeviceSetReport.restype = c_int32

    def __enter__(self) -> Self:
        self.disconnected = False
        self._dev = None

        def cfstr(text: str) -> c_void_p:
            ptr: c_void_p = self._cf.CFStringCreateWithCString(
                None, text.encode("utf-8"), K_CF_STRING_ENCODING_UTF8
            )
            if not ptr:
                raise RuntimeError(f"CFStringCreateWithCString failed for {text!r}")
            return ptr

        def cfnum(val: int) -> c_void_p:
            num = c_int32(val)
            ptr: c_void_p = self._cf.CFNumberCreate(None, K_CF_NUMBER_SINT32_TYPE, byref(num))
            if not ptr:
                raise RuntimeError(f"CFNumberCreate failed for {val}")
            return ptr

        mgr: c_void_p = self._iokit.IOHIDManagerCreate(None, K_IOHID_OPTIONS_TYPE_NONE)
        if not mgr:
            raise RuntimeError("IOHIDManagerCreate returned NULL")
        self._mgr = mgr

        keys = (c_void_p * 2)(cfstr("VendorID"), cfstr("ProductID"))
        vals = (c_void_p * 2)(cfnum(VENDOR_ID), cfnum(PRODUCT_ID))
        matching: c_void_p = self._cf.CFDictionaryCreate(
            None, keys, vals, 2, byref(self._key_cb), byref(self._val_cb)
        )
        for ref in (keys[0], keys[1], vals[0], vals[1]):
            if ref:
                self._cf.CFRelease(ref)
        if not matching:
            self._cf.CFRelease(mgr)
            self._mgr = None
            raise RuntimeError("CFDictionaryCreate returned NULL")

        run_loop: c_void_p = self._cf.CFRunLoopGetCurrent()
        self._run_loop = run_loop
        self._iokit.IOHIDManagerSetDeviceMatching(mgr, matching)
        self._cf.CFRelease(matching)
        self._iokit.IOHIDManagerScheduleWithRunLoop(mgr, run_loop, self._default_mode)

        @self._DeviceCallback  # type: ignore[untyped-decorator]
        def on_removed(
            _ctx: int | None,
            _result: int,
            _sender: int | None,
            _device: int | None,
        ) -> None:
            self.disconnected = True
            self.stop()

        self._remove_cb_ref = on_removed
        self._iokit.IOHIDManagerRegisterDeviceRemovalCallback(mgr, on_removed, None)

        rc: int = self._iokit.IOHIDManagerOpen(mgr, K_IOHID_OPTIONS_TYPE_NONE)
        if rc != 0:
            raise RuntimeError(f"Failed to open IOHIDManager (IOReturn=0x{rc & 0xFFFFFFFF:08x})")

        dev_set: c_void_p = self._iokit.IOHIDManagerCopyDevices(mgr)
        count: int = self._cf.CFSetGetCount(dev_set) if dev_set else 0
        if not dev_set or count == 0:
            if dev_set:
                self._cf.CFRelease(dev_set)
            self._iokit.IOHIDManagerUnscheduleFromRunLoop(mgr, run_loop, self._default_mode)
            self._iokit.IOHIDManagerClose(mgr, K_IOHID_OPTIONS_TYPE_NONE)
            self._cf.CFRelease(mgr)
            self._mgr = None
            raise FileNotFoundError("Google dLight (0x18d1:0x800b) not found on USB.")

        devs = (c_void_p * count)()
        self._cf.CFSetGetValues(dev_set, devs)
        self._dev = devs[0]
        self._cf.CFRelease(dev_set)

        @self._ReportCallback  # type: ignore[untyped-decorator]
        def on_report(
            _ctx: int | None,
            result: int,
            _sender: int | None,
            _report_type: int,
            report_id: int,
            report_ptr: int,
            report_len: int,
        ) -> None:
            if result != 0:
                return
            self.chunk_count += 1
            ptr = ctypes.cast(report_ptr, POINTER(c_uint8))
            raw = bytes(ptr[:report_len])
            self._chunks.append((report_id, extract_hid_chunk_payload(report_id, raw)))

        self._report_cb_ref = on_report
        self._iokit.IOHIDDeviceRegisterInputReportCallback(
            self._dev, self._report_buf, 65, on_report, None
        )
        # Allow macOS DriverKit AppleUserUSBHostHIDDevice Mach port to finish arming
        self._cf.CFRunLoopRunInMode(self._default_mode, 0.05, False)
        self._chunks.clear()
        return self

    def __exit__(self, *_exc: object) -> None:
        if self._mgr is not None:
            if self._run_loop is not None:
                self._iokit.IOHIDManagerUnscheduleFromRunLoop(
                    self._mgr, self._run_loop, self._default_mode
                )
            self._iokit.IOHIDManagerClose(self._mgr, K_IOHID_OPTIONS_TYPE_NONE)
            self._cf.CFRelease(self._mgr)
            self._mgr = None
        self._dev = None
        self._run_loop = None

    def stop(self) -> None:
        if self._run_loop is not None:
            self._cf.CFRunLoopStop(self._run_loop)

    def send_output_report(self, report_id: int, report_bytes: bytes) -> None:
        validate_hid_output_report_id(report_id)
        if self._dev is None:
            raise RuntimeError("HID device is not open")
        cbuf = (c_uint8 * len(report_bytes)).from_buffer_copy(report_bytes)
        rc: int = self._iokit.IOHIDDeviceSetReport(
            self._dev, K_IOHID_REPORT_TYPE_OUTPUT, report_id, cbuf, len(report_bytes)
        )
        if rc != 0:
            raise RuntimeError(f"IOHIDDeviceSetReport failed (IOReturn=0x{rc & 0xFFFFFFFF:08x})")

    def poll_chunks(self, timeout_s: float) -> list[tuple[int, bytes]]:
        self._cf.CFRunLoopRunInMode(self._default_mode, timeout_s, False)
        out = list(self._chunks)
        self._chunks.clear()
        return out

from __future__ import annotations

import io
import json
import struct
import tarfile
import zipfile
from pathlib import Path

import pytest

from open_dlight.artifact_intel import (
    decode_xtensa_instructions,
    inspect_esp32_dump_artifact,
    inspect_megawin_devkit_artifact,
    inspect_pwm_luts_artifact,
)


def _pack_l32r(pc: int, reg_t: int, target_lit_vaddr: int) -> bytes:
    pc_aligned = (pc + 3) & ~3
    delta_words = (target_lit_vaddr - pc_aligned) // 4
    imm16 = (delta_words + 0x10000) & 0xFFFF
    return bytes([((reg_t & 0x0F) << 4) | 0x01, imm16 & 0xFF, (imm16 >> 8) & 0xFF])


def _pack_movi_n(reg_s: int, imm7: int) -> bytes:
    raw = imm7 & 0x7F
    b0 = (((raw >> 4) & 0x07) << 4) | 0x0C
    b1 = ((raw & 0x0F) << 4) | (reg_s & 0x0F)
    return bytes([b0, b1])


def _pack_movi(reg_t: int, imm12: int) -> bytes:
    raw = imm12 & 0xFFF
    b0 = ((reg_t & 0x0F) << 4) | 0x02
    b1 = 0xA0 | ((raw >> 8) & 0x0F)
    b2 = raw & 0xFF
    return bytes([b0, b1, b2])


def _build_synthetic_ged7_ota0() -> bytes:
    # Build a minimal valid 0xE9 ESP32 app image containing DROM + IROM with real Xtensa opcodes
    drom_base = 0x3F400020
    drom = bytearray(0x600)
    # esp_app_desc_t at offset 0 of DROM (file offset 0x20)
    drom[0:4] = (0xABCD5432).to_bytes(4, "little")
    drom[16:28] = b"f42923e-sim\x00"
    drom[48:60] = b"Google_Lamp\x00"
    drom[80:89] = b"09:39:28\x00"
    drom[96:108] = b"Jun 10 2022\x00"
    drom[112:120] = b"v4.3.2\x00\x00"

    cursor = 0x120

    def put_str(text: str) -> int:
        nonlocal cursor
        raw = text.encode("ascii") + b"\x00"
        drom[cursor : cursor + len(raw)] = raw
        va = drom_base + cursor
        cursor = (cursor + len(raw) + 3) & ~3
        return va

    s_hw = put_str("initialize_hw_ver")
    s_usb = put_str("initialize_usb_connection")
    s_lamp = put_str("initialize_lamp")
    s_touch = put_str("initialize_touch_ic")
    s_pwm_err = put_str("malloc pwm %d failed!\n")
    _ = put_str("/D:/esp-homekit-sdk/customers/Google_Lamp/main/src/app_hal.c")
    _ = put_str("D:/esp-homekit-sdk/customers/Google_Lamp/components/hsw_touch/hsw_touch_wtc401.c")
    _ = put_str("QUERY_DEVICE_INFO")
    _ = put_str("SSID_CONNECT")
    _ = put_str("UPDATE")
    _ = put_str("_ged7")

    irom_base = 0x400D0020
    irom = bytearray(0x800)
    lit_cur = 0x00

    def put_lit(u32: int) -> int:
        nonlocal lit_cur
        struct.pack_into("<I", irom, lit_cur, u32 & 0xFFFFFFFF)
        va = irom_base + lit_cur
        lit_cur += 4
        return va

    lit_hw_mask = put_lit(0x00680010)  # bits 4, 19, 21, 22
    lit_hw_str = put_lit(s_hw)
    lit_usb_str = put_lit(s_usb)
    lit_baud = put_lit(115200)
    lit_gate_mask = put_lit(0x00008000)  # bit 15
    lit_lamp_str = put_lit(s_lamp)
    lit_touch_str = put_lit(s_touch)
    lit_pwm_err = put_lit(s_pwm_err)
    lit_pwm_freq = put_lit(20000)

    code_cur = 0x200

    def emit(b: bytes) -> int:
        nonlocal code_cur
        pc = irom_base + code_cur
        irom[code_cur : code_cur + len(b)] = b
        code_cur += len(b)
        return pc

    def align4() -> None:
        nonlocal code_cur
        code_cur = (code_cur + 3) & ~3

    # 1. initialize_hw_ver
    align4()
    emit(b"\x36\x41\x00")  # entry a1, 32
    emit(_pack_l32r(irom_base + code_cur, 2, lit_hw_mask))
    emit(_pack_l32r(irom_base + code_cur, 3, lit_hw_str))
    emit(b"\x1d\xf0")  # retw.n

    # 2. initialize_usb_connection (115200, rx=5, tx=18)
    align4()
    emit(b"\x36\x41\x00")
    emit(_pack_l32r(irom_base + code_cur, 11, lit_usb_str))
    emit(_pack_l32r(irom_base + code_cur, 13, lit_baud))
    emit(_pack_movi_n(12, 5))
    emit(_pack_movi_n(11, 18))
    emit(b"\x1d\xf0")

    # 3. initialize_lamp (gate=15, cool=32, warm=33)
    align4()
    emit(b"\x36\x41\x00")
    emit(_pack_l32r(irom_base + code_cur, 8, lit_gate_mask))
    emit(_pack_movi(10, 15))
    emit(_pack_movi(2, 100))
    emit(_pack_movi_n(2, 32))
    emit(_pack_movi_n(2, 33))
    emit(_pack_l32r(irom_base + code_cur, 11, lit_lamp_str))
    emit(b"\x1d\xf0")

    # 4. initialize_touch_ic (WTC401 26,25,34,35,14,27,12, slider=120; TK18 14,27,25, slider=130)
    align4()
    emit(b"\x36\x41\x00")
    emit(_pack_l32r(irom_base + code_cur, 11, lit_touch_str))
    for pin in (26, 25, 34, 35, 14, 27, 12):
        emit(_pack_movi_n(8, pin))
    emit(_pack_movi(9, 120))
    for pin in (14, 27, 25):
        emit(_pack_movi_n(8, pin))
    emit(_pack_movi(9, 130))
    emit(b"\x1d\xf0")

    # 5. hsw_pwm_create (freq=20000, bits=10)
    align4()
    emit(b"\x36\x41\x00")
    emit(_pack_l32r(irom_base + code_cur, 10, lit_pwm_err))
    emit(_pack_l32r(irom_base + code_cur, 8, lit_pwm_freq))
    emit(_pack_movi_n(9, 10))
    emit(b"\x1d\xf0")

    hdr = struct.pack("<BBBBI", 0xE9, 2, 2, 0x20, 0x40081000) + b"\x00" * 16
    seg0 = struct.pack("<II", drom_base, len(drom)) + bytes(drom)
    seg1 = struct.pack("<II", irom_base, len(irom)) + bytes(irom)
    return hdr + seg0 + seg1


def test_xtensa_decoder_and_esp32_artifact_inspector(tmp_path: Path) -> None:
    ota0_bytes = _build_synthetic_ged7_ota0()
    # Embed ota0 inside a synthetic 4 MiB flash image + .dlight-backup.tar.gz
    flash = bytearray(0x40000)
    entry = bytearray(32)
    entry[0:2] = b"\xaa\x50"
    entry[2] = 0x00
    entry[3] = 0x10
    entry[4:8] = (0x20000).to_bytes(4, "little")
    entry[8:12] = (0x20000).to_bytes(4, "little")
    entry[12:17] = b"ota_0"
    flash[0x8000:0x8020] = entry
    flash[0x8020:0x8040] = b"\xff" * 32
    flash[0x20000 : 0x20000 + len(ota0_bytes)] = ota0_bytes

    tar_path = tmp_path / "sim.dlight-backup.tar.gz"
    with tarfile.open(tar_path, "w:gz") as tf:
        ti = tarfile.TarInfo("flash.bin")
        ti.size = len(flash)
        tf.addfile(ti, io.BytesIO(bytes(flash)))

    report = inspect_esp32_dump_artifact(tar_path)
    assert report["partitions"][0]["label"] == "ota_0"
    assert report["apps"][0]["project_name"] == "Google_Lamp"
    assert any("app_hal.c" in src for src in report["oem_source_files"])
    assert "UPDATE" in report["protocol_tokens"]

    pins = report["ged7_hardware_profile"]
    assert pins["megawin_uart"] == {"baud": 115200, "tx_gpio": 18, "rx_gpio": 5}
    assert pins["led_pwm"]["cool_gpio"] == 32
    assert pins["led_pwm"]["warm_gpio"] == 33
    assert pins["led_pwm"]["driver_gate_gpio"] == 15
    assert pins["led_pwm"]["freq_hz"] == 20000
    assert pins["led_pwm"]["timer_bits"] == 10
    assert pins["hw_rev_strapping_gpios"] == [4, 19, 21, 22]
    assert pins["touch_wtc401_spi"]["slider_max"] == 120
    assert pins["touch_tk18_i2c"]["slider_max"] == 130

    # Also accepts raw standalone 0xE9 app binary directly
    direct = inspect_esp32_dump_artifact(ota0_bytes)
    assert direct["ged7_hardware_profile"]["megawin_uart"]["baud"] == 115200

    # Direct unit check of decode_xtensa_instructions edge cases & CLI analyze-dump output
    from open_dlight.cli import main

    assert main(["analyze-dump", str(tar_path)]) == 0
    ops = decode_xtensa_instructions(
        0x400D0200,
        b"\x36\x41\x00" + _pack_movi_n(3, -5) + _pack_movi(4, -10) + b"\x1d\xf0\x36",
    )
    assert [o.mnemonic for o in ops] == ["entry", "movi.n", "movi", "retw.n"]
    assert ops[1].imm == -5
    assert ops[2].imm == -10

    # Fail-closed & malformed-image edge cases
    with pytest.raises(FileNotFoundError):
        inspect_esp32_dump_artifact(tmp_path / "missing_dump.bin")
    empty_tar = tmp_path / "empty.tar.gz"
    with tarfile.open(empty_tar, "w:gz"):
        pass
    with pytest.raises(ValueError, match=r"flash\.bin"):
        inspect_esp32_dump_artifact(empty_tar)
    assert inspect_esp32_dump_artifact(b"\xe9\x02short")["ged7_hardware_profile"] == {}
    # Truncated segment payload & app with missing anchors
    trunc_seg = struct.pack("<BBBBI", 0xE9, 1, 2, 0x20, 0x40081000) + b"\x00" * 16
    trunc_seg += struct.pack("<II", 0x3F400020, 9999) + b"abc"
    assert inspect_esp32_dump_artifact(trunc_seg)["ged7_hardware_profile"] == {}
    no_anchor = (
        struct.pack("<BBBBI", 0xE9, 2, 2, 0x20, 0x40081000)
        + b"\x00" * 16
        + struct.pack("<II", 0x3F400020, 48)
        + b"initialize_hw_ver\x00initialize_lamp\x00"
        + b"\x00" * 14
        + struct.pack("<II", 0x400D0020, 16)
        + struct.pack("<I", 0x3F400020 + 18)
        + b"\x00" * 12
    )
    assert inspect_esp32_dump_artifact(no_anchor)["ged7_hardware_profile"] == {}


def test_megawin_devkit_and_pwm_luts_inspectors(tmp_path: Path) -> None:
    zpath = tmp_path / "MG84FL54BD_DevKit_sim.bin"
    with zipfile.ZipFile(zpath, "w") as zf:
        zf.writestr(
            "(3) EasyPOD/(1) FW_SampleCode/Usb_Dsc.H",
            "0x12, 0x01, 0x10, 0x01, 0x00, 0x00, 0x00, 0x08 // bMaxPacketSize\n",
        )
        zf.writestr(
            "(3) EasyPOD/(1) FW_SampleCode/Define.H",
            "#define XTAL_12Mhz\n#define USB_VID 0xE6A\n#define USB_PID 0x317\n",
        )
        zf.writestr(
            "(3) EasyPOD/(1) FW_SampleCode/Lst/EasyPOD.m51",
            "CODE 04CFH 0106H UNIT ?PR?_DFU_WRITE?DFU\nCODE 0E37H 0003H UNIT ?PR?_REBOOT_MCU?MCU\n",
        )
        zf.writestr(
            "(7) Reference Design/(1) EasyPOD_UART/FW_SampleCode/Lst/UART.lst",
            (
                "XRAM total 576(0~575) bytes\n"
                "while( Uart.Tx_Busy == SET );\n"
                "SBUF = Buffer[i];\n"
                "case BR_115200:\nTH1 = 0xF3;\n"
            ),
        )
        zf.writestr(
            "(6) DFU/(1) SourceCode/DFUDlg.cpp",
            'm_strPID = _T("030B");\nm_strVID = _T("0E6A");\n',
        )

    mg = inspect_megawin_devkit_artifact(zpath)
    assert mg["xram_total_bytes"] == 576
    assert mg["xtal_mhz"] == 12
    assert mg["usb_descriptor"]["ep0_max_packet_bytes"] == 8
    assert mg["uart_bridge_proof"]["busy_polls_tx_before_usb_ack"] is True
    assert mg["uart_bridge_proof"]["supports_115200_th1_0xf3"] is True
    assert mg["dfu_hazard_proof"]["dfu_linked_in_easypod_lib"] is True
    assert mg["dfu_hazard_proof"]["isp_vid_pid"] == "0x0E6A:0x030B"

    # Also test directory mode + missing path error + invalid file error
    unpack_dir = tmp_path / "unpacked"
    with zipfile.ZipFile(zpath, "r") as zf:
        for member in zf.namelist():
            dest = unpack_dir / member
            dest.parent.mkdir(parents=True, exist_ok=True)
            dest.write_bytes(zf.read(member))
    assert inspect_megawin_devkit_artifact(unpack_dir)["xram_total_bytes"] == 576
    with pytest.raises(FileNotFoundError):
        inspect_megawin_devkit_artifact(tmp_path / "nonexistent")
    bad_file = tmp_path / "not_a_zip.txt"
    bad_file.write_text("plain", encoding="utf-8")
    with pytest.raises(ValueError, match="Unsupported"):
        inspect_megawin_devkit_artifact(bad_file)
    empty_devkit_dir = tmp_path / "empty_devkit"
    empty_devkit_dir.mkdir()
    assert inspect_megawin_devkit_artifact(empty_devkit_dir)["xtal_mhz"] is None

    # Test PWM LUT inspector (JSON + .tar.gz bundle)
    lut_file = tmp_path / "luts.json"
    luts_obj = {
        "luts": {
            "0": [{"warm_duty": 0, "cool_duty": (i + 1) * 10} for i in range(100)],
            "17": [{"warm_duty": (i + 1) * 5, "cool_duty": (i + 1) * 5} for i in range(100)],
            "34": [{"warm_duty": (i + 1) * 10, "cool_duty": 0} for i in range(100)],
            "35": [{"warm_duty": 0, "cool_duty": 0} for i in range(100)],
        }
    }
    lut_file.write_text(json.dumps(luts_obj), encoding="utf-8")
    lut_report = inspect_pwm_luts_artifact(lut_file)
    assert lut_report["active_table_count"] == 3
    assert lut_report["zero_padded_table_ids"] == [35]
    assert lut_report["max_combined_duty_permille"] == 1000
    assert lut_report["all_tables_monotonic_total_duty"] is True
    assert lut_report["sample_ledc_10bit"]["step_100_max_compare"] == 1024

    lut_tar = tmp_path / "lut_bundle.dlight-backup.tar.gz"
    with tarfile.open(lut_tar, "w:gz") as tf:
        raw_lut = json.dumps(luts_obj["luts"]["17"]).encode("utf-8")
        ti = tarfile.TarInfo("lut.json")
        ti.size = len(raw_lut)
        tf.addfile(ti, io.BytesIO(raw_lut))
    assert inspect_pwm_luts_artifact(lut_tar)["active_table_count"] == 1
    empty_lut_tar = tmp_path / "empty_lut.tar.gz"
    with tarfile.open(empty_lut_tar, "w:gz"):
        pass
    with pytest.raises(ValueError, match=r"lut\.json"):
        inspect_pwm_luts_artifact(empty_lut_tar)
    non_mono = tmp_path / "non_mono.json"
    non_mono.write_text(
        json.dumps([{"warm_duty": 50, "cool_duty": 0}, {"warm_duty": 10, "cool_duty": 0}]),
        encoding="utf-8",
    )
    assert inspect_pwm_luts_artifact(non_mono)["all_tables_monotonic_total_duty"] is False
    with pytest.raises(FileNotFoundError):
        inspect_pwm_luts_artifact(tmp_path / "missing_lut.json")

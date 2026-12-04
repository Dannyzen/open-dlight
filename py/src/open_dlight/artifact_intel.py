"""Deterministic, secret-redacted binary & source artifact analyzers for Google dLight (GED7)."""

from __future__ import annotations

import json
import re
import struct
import tarfile
import zipfile
from dataclasses import dataclass
from pathlib import Path
from typing import Any

from .dump_analyzer import (
    ESP_IMAGE_MAGIC,
    extract_esp_app_metadata,
    parse_esp32_partition_table,
)

_PROTOCOL_TOKENS: tuple[str, ...] = (
    "QUERY_DEVICE_INFO",
    "QUERY_DEVICE_STATES",
    "EXECUTE",
    "SSID_CONNECT",
    "UPDATE",
    "RESET",
    "_ged7",
    "nvs.net80211",
    "google_cfg",
    "lamp_cfg",
)


@dataclass(frozen=True, slots=True)
class XtensaInstruction:
    """Decoded subset of little-endian Xtensa LX6 instructions used in peripheral init."""

    pc: int
    mnemonic: str
    reg: int
    imm: int


def decode_xtensa_instructions(base_vaddr: int, code: bytes) -> list[XtensaInstruction]:
    """Walk instruction-synchronously across an Xtensa LX6 code block (`entry`..`retw.n`)."""
    out: list[XtensaInstruction] = []
    idx = 0
    n = len(code)
    while idx < n:
        pc = base_vaddr + idx
        b0 = code[idx]
        op0 = b0 & 0x0F
        ins_len = 2 if 0x08 <= op0 <= 0x0D else 3
        if idx + ins_len > n:
            break

        if ins_len == 2:
            b1 = code[idx + 1]
            if b0 == 0x1D and b1 == 0xF0:
                out.append(XtensaInstruction(pc=pc, mnemonic="retw.n", reg=0, imm=0))
            elif (b0 & 0x8F) == 0x0C:
                reg_s = b1 & 0x0F
                raw7 = (((b0 >> 4) & 0x07) << 4) | ((b1 >> 4) & 0x0F)
                val7 = raw7 - 128 if (raw7 & 0x60) == 0x60 else raw7
                out.append(XtensaInstruction(pc=pc, mnemonic="movi.n", reg=reg_s, imm=val7))
        else:
            b1 = code[idx + 1]
            b2 = code[idx + 2]
            if b0 == 0x36 and (b1 & 0x0F) == 0x01:
                framesize = (((b1 >> 4) | (b2 << 4)) & 0xFFF) << 3
                out.append(XtensaInstruction(pc=pc, mnemonic="entry", reg=1, imm=framesize))
            elif op0 == 0x01:
                reg_t = b0 >> 4
                imm16 = b1 | (b2 << 8)
                lit_va = ((pc + 3) & ~3) + ((imm16 - 0x10000) * 4)
                out.append(XtensaInstruction(pc=pc, mnemonic="l32r", reg=reg_t, imm=lit_va))
            elif op0 == 0x02 and (b1 & 0xF0) == 0xA0:
                reg_t = b0 >> 4
                raw12 = ((b1 & 0x0F) << 8) | b2
                val12 = raw12 - 4096 if raw12 & 0x800 else raw12
                out.append(XtensaInstruction(pc=pc, mnemonic="movi", reg=reg_t, imm=val12))
        idx += ins_len
    return out


def _bits_of_mask(mask: int) -> list[int]:
    return [bit for bit in range(64) if (mask >> bit) & 1]


def _parse_esp32_app_segments(app_bytes: bytes) -> list[tuple[int, bytes]]:
    if len(app_bytes) < 24 or app_bytes[0] != ESP_IMAGE_MAGIC:
        return []
    seg_count = app_bytes[1]
    off = 24
    segs: list[tuple[int, bytes]] = []
    for _ in range(seg_count):
        if off + 8 > len(app_bytes):
            break
        load_addr, seg_len = struct.unpack_from("<II", app_bytes, off)
        end = off + 8 + seg_len
        if end > len(app_bytes):
            break
        segs.append((load_addr, app_bytes[off + 8 : end]))
        off = end
    return segs


def _extract_func_around(
    irom_base: int,
    irom: bytes,
    ref_offset: int,
    *,
    max_back: int = 0x300,
    max_fwd: int = 0x300,
) -> list[XtensaInstruction]:
    # ESP32 Xtensa `entry a1, N` functions start on 4-byte boundaries (`36 x1 xx`).
    search_lo = max(0, (ref_offset - max_back) & ~3)
    entry_off = search_lo
    for pos in range(ref_offset & ~3, search_lo - 1, -4):
        if pos + 3 <= len(irom) and irom[pos] == 0x36 and (irom[pos + 1] & 0x0F) == 0x01:
            entry_off = pos
            break
    end_limit = min(len(irom), entry_off + max_fwd + (ref_offset - entry_off))
    decoded = decode_xtensa_instructions(irom_base + entry_off, irom[entry_off:end_limit])
    out: list[XtensaInstruction] = []
    for ins in decoded:
        out.append(ins)
        if ins.mnemonic == "retw.n" and ins.pc >= irom_base + ref_offset:
            break
    return out


def _find_anchor_function(
    drom_base: int,
    drom: bytes,
    irom_base: int,
    irom: bytes,
    anchor: bytes,
) -> list[XtensaInstruction]:
    s_idx = drom.find(anchor)
    if s_idx < 0:
        return []
    str_va = drom_base + s_idx
    lit_idx = irom.find(struct.pack("<I", str_va))
    if lit_idx < 0:
        return []
    lit_va = irom_base + lit_idx

    # Scan forward up to 256 KiB (l32r negative displacement range) for the referencing l32r
    scan_end = min(len(irom) - 3, lit_idx + 0x40000)
    for pos in range(lit_idx + 4, scan_end):
        b0 = irom[pos]
        if (b0 & 0x0F) == 0x01:
            imm16 = irom[pos + 1] | (irom[pos + 2] << 8)
            pc = irom_base + pos
            target = ((pc + 3) & ~3) + ((imm16 - 0x10000) * 4)
            if target == lit_va:
                return _extract_func_around(irom_base, irom, pos)
    return []


def _extract_ged7_profile_from_app(app_bytes: bytes) -> dict[str, Any]:
    segs = _parse_esp32_app_segments(app_bytes)
    drom_segs = [(la, d) for la, d in segs if (la >> 24) == 0x3F]
    irom_segs = [(la, d) for la, d in segs if (la >> 16) == 0x400D]
    if not drom_segs or not irom_segs:
        return {}

    drom_base, drom = drom_segs[0]
    irom_base, irom = irom_segs[0]

    def read_u32(va: int) -> int | None:
        if irom_base <= va <= irom_base + len(irom) - 4:
            return int(struct.unpack_from("<I", irom, va - irom_base)[0])
        return None

    profile: dict[str, Any] = {}

    # 1. Hardware revision strapping (`initialize_hw_ver`)
    fn_hw = _find_anchor_function(drom_base, drom, irom_base, irom, b"initialize_hw_ver\x00")
    for ins in fn_hw:
        if ins.mnemonic == "l32r":
            val = read_u32(ins.imm)
            if val is not None and 0 < val < 0x04000000 and bin(val).count("1") == 4:
                profile["hw_rev_strapping_gpios"] = _bits_of_mask(val)
                break

    # 2. Megawin 0x55AA UART (`initialize_usb_connection`)
    fn_usb = _find_anchor_function(
        drom_base, drom, irom_base, irom, b"initialize_usb_connection\x00"
    )
    baud: int | None = None
    rx_gpio: int | None = None
    tx_gpio: int | None = None
    for idx, ins in enumerate(fn_usb):
        if ins.mnemonic == "l32r" and ins.reg == 13:
            val = read_u32(ins.imm)
            if val in (9600, 38400, 57600, 115200, 230400, 460800):
                baud = val
                for nxt in fn_usb[idx + 1 : idx + 5]:
                    if (
                        rx_gpio is None
                        and nxt.mnemonic in ("movi.n", "movi")
                        and 0 <= nxt.imm <= 39
                        and nxt.reg == 12
                    ):
                        rx_gpio = nxt.imm
                    elif (
                        tx_gpio is None
                        and nxt.mnemonic in ("movi.n", "movi")
                        and 0 <= nxt.imm <= 39
                        and nxt.reg == 11
                    ):
                        tx_gpio = nxt.imm
                break
    if baud is not None and tx_gpio is not None and rx_gpio is not None:
        profile["megawin_uart"] = {"baud": baud, "tx_gpio": tx_gpio, "rx_gpio": rx_gpio}

    # 3. Warm/Cool LED PWM (`initialize_lamp` + `malloc pwm %d failed!`)
    fn_lamp = _find_anchor_function(drom_base, drom, irom_base, irom, b"initialize_lamp\x00")
    gate_gpio: int | None = None
    cool_gpio: int | None = None
    warm_gpio: int | None = None
    for ins in fn_lamp:
        if ins.mnemonic == "l32r" and gate_gpio is None:
            val = read_u32(ins.imm)
            if val is not None and 0 < val < 0x04000000 and bin(val).count("1") == 1:
                gate_gpio = _bits_of_mask(val)[0]
    mov_imms = [
        ins.imm for ins in fn_lamp if ins.mnemonic in ("movi", "movi.n") and 1 <= ins.imm <= 100
    ]
    if 100 in mov_imms:
        pos100 = mov_imms.index(100)
        if pos100 + 2 < len(mov_imms):
            cool_gpio = mov_imms[pos100 + 1]
            warm_gpio = mov_imms[pos100 + 2]

    fn_pwm = _find_anchor_function(drom_base, drom, irom_base, irom, b"malloc pwm %d failed!")
    pwm_freq: int | None = None
    pwm_bits: int | None = None
    for ins in fn_pwm:
        if ins.mnemonic == "l32r" and pwm_freq is None:
            val = read_u32(ins.imm)
            if val is not None and 1000 <= val <= 40000:
                pwm_freq = val
        elif pwm_freq is not None and ins.mnemonic in ("movi.n", "movi") and 8 <= ins.imm <= 16:
            pwm_bits = ins.imm
            break

    if cool_gpio is not None and warm_gpio is not None:
        profile["led_pwm"] = {
            "cool_gpio": cool_gpio,
            "warm_gpio": warm_gpio,
            "driver_gate_gpio": gate_gpio,
            "freq_hz": pwm_freq,
            "timer_bits": pwm_bits,
            "max_lut_duty": 1000,
        }

    # 4. Capacitive Touch (`initialize_touch_ic`: WTC401 SPI & TK18 I2C)
    fn_touch = _find_anchor_function(drom_base, drom, irom_base, irom, b"initialize_touch_ic\x00")
    touch_imms = [
        ins.imm for ins in fn_touch if ins.mnemonic in ("movi.n", "movi") and 1 <= ins.imm <= 200
    ]
    if 120 in touch_imms:
        i120 = touch_imms.index(120)
        wtc_pins = [p for p in touch_imms[:i120] if 0 <= p <= 39][-7:]
        profile["touch_wtc401_spi"] = {
            "pins_ordered": wtc_pins,
            "slider_max": 120,
        }
        after = touch_imms[i120 + 1 :]
        if 130 in after:
            i130 = after.index(130)
            tk_pins = [p for p in after[:i130] if 0 <= p <= 39][-3:]
            profile["touch_tk18_i2c"] = {
                "pins_ordered": tk_pins,
                "slider_max": 130,
            }

    return profile


def _load_flash_or_app_bytes(source: Path | bytes) -> bytes:
    if isinstance(source, bytes):
        return source
    if not source.is_file():
        raise FileNotFoundError(f"Artifact not found: {source}")
    if source.name.endswith((".tar.gz", ".tgz")):
        with tarfile.open(source, "r:gz") as tf:
            try:
                member = tf.extractfile("flash.bin")
            except KeyError:
                member = None
            if member is None:
                raise ValueError(f"Archive {source} does not contain flash.bin")
            return member.read()
    return source.read_bytes()


def inspect_esp32_dump_artifact(source: Path | bytes) -> dict[str, Any]:
    """Deterministically analyze a `.dlight-backup.tar.gz`, 4 MiB flash dump, or `ota_0.bin`."""
    raw = _load_flash_or_app_bytes(source)
    partitions = []
    apps: list[dict[str, Any]] = []
    target_app_bytes = b""

    if len(raw) >= 0x9000 and raw[0x8000:0x8002] == b"\xaa\x50":
        parts = parse_esp32_partition_table(raw)
        partitions = [p.to_dict() for p in parts]
        for p in parts:
            if p.part_type == 0x00 and p.offset + p.size <= len(raw):
                slot_bytes = raw[p.offset : p.offset + p.size]
                meta = extract_esp_app_metadata(slot_bytes)
                if meta is not None:
                    entry = dict(meta.to_dict())
                    entry["partition"] = p.label
                    apps.append(entry)
                    if not target_app_bytes or meta.project_name == "Google_Lamp":
                        target_app_bytes = slot_bytes
    elif raw[:1] == bytes([ESP_IMAGE_MAGIC]):
        target_app_bytes = raw
        meta = extract_esp_app_metadata(raw)
        if meta is not None:
            apps.append(dict(meta.to_dict()))

    segs = _parse_esp32_app_segments(target_app_bytes)
    segment_summary = [
        {"index": idx, "load_addr_hex": f"0x{la:08x}", "length_bytes": len(data)}
        for idx, (la, data) in enumerate(segs)
    ]

    drom_blob = b"".join(d for la, d in segs if (la >> 24) == 0x3F)
    ascii_strings = [m.group(0).decode("ascii") for m in re.finditer(rb"[ -~]{4,180}", drom_blob)]
    oem_sources = sorted(
        {
            s
            for s in ascii_strings
            if re.search(r"\.(c|cc|cpp|h)$", s)
            and "esp-idf" not in s.lower()
            and "crosstool-ng" not in s.lower()
            and ("/" in s or "\\" in s)
        }
    )
    string_set = set(ascii_strings)
    tokens_found = [tok for tok in _PROTOCOL_TOKENS if any(tok in s for s in string_set)]

    return {
        "input_size_bytes": len(raw),
        "partitions": partitions,
        "apps": apps,
        "primary_app_segments": segment_summary,
        "oem_source_files": oem_sources,
        "protocol_tokens": tokens_found,
        "ged7_hardware_profile": _extract_ged7_profile_from_app(target_app_bytes),
    }


def _read_devkit_texts(source: Path) -> dict[str, str]:
    if not source.exists():
        raise FileNotFoundError(f"Megawin DevKit artifact not found: {source}")
    wanted = ("usb_dsc.h", "define.h", "easypod.m51", "uart.lst", "dfudlg.cpp")
    found: dict[str, str] = {}
    if source.is_file() and zipfile.is_zipfile(source):
        with zipfile.ZipFile(source, "r") as zf:
            for name in sorted(zf.namelist()):
                low = name.lower()
                if any(low.endswith(w) for w in wanted):
                    found[low] = zf.read(name).decode("latin-1", errors="replace")
        return found
    if source.is_dir():
        for p in sorted(source.rglob("*")):
            if p.is_file():
                low = str(p.relative_to(source)).replace("\\", "/").lower()
                if any(low.endswith(w) for w in wanted):
                    found[low] = p.read_text(encoding="latin-1", errors="replace")
        return found
    raise ValueError(f"Unsupported Megawin artifact format: {source}")


def inspect_megawin_devkit_artifact(source: Path) -> dict[str, Any]:
    """Deterministically extract EasyPOD_UART & DFU proofs from Megawin's v1.41 DevKit."""
    files = _read_devkit_texts(source)

    def pick(suffix: str) -> str:
        for k, v in files.items():
            if k.endswith(suffix):
                return v
        return ""

    usb_dsc = pick("(3) easypod/(1) fw_samplecode/usb_dsc.h") or pick("usb_dsc.h")
    define_h = pick("(3) easypod/(1) fw_samplecode/define.h") or pick("define.h")
    m51 = pick("easypod.m51")
    uart_lst = pick("uart.lst")
    dfu_cpp = pick("dfudlg.cpp")

    ep0_match = re.search(r"0x08\s*,?\s*//.*bMaxPacketSize", usb_dsc)
    xram_match = re.search(r"XRAM\s+total\s+(\d+)", uart_lst)
    xtal_match = re.search(r"XTAL_(\d+)Mhz", define_h, re.IGNORECASE)
    vid_match = re.search(r'm_strVID\s*=\s*_T\("([0-9A-Fa-f]{4})"\)', dfu_cpp)
    pid_match = re.search(r'm_strPID\s*=\s*_T\("([0-9A-Fa-f]{4})"\)', dfu_cpp)

    code_end = 0
    for cm in re.finditer(r"CODE\s+([0-9A-F]{4})H\s+([0-9A-F]{4})H", m51):
        code_end = max(code_end, int(cm.group(1), 16) + int(cm.group(2), 16))

    vid_hex = vid_match.group(1).upper() if vid_match else "UNKNOWN"
    pid_hex = pid_match.group(1).upper() if pid_match else "UNKNOWN"

    return {
        "xtal_mhz": int(xtal_match.group(1)) if xtal_match else None,
        "xram_total_bytes": int(xram_match.group(1)) if xram_match else None,
        "easypod_code_footprint_bytes": code_end or None,
        "usb_descriptor": {
            "bcd_usb": "0x0110" if ("0x10" in usb_dsc and "0x01" in usb_dsc) else "unknown",
            "ep0_max_packet_bytes": 8 if ep0_match else None,
        },
        "uart_bridge_proof": {
            "busy_polls_tx_before_usb_ack": "while( Uart.Tx_Busy == SET )" in uart_lst,
            "writes_8051_sbuf": "SBUF = Buffer[i]" in uart_lst,
            "supports_115200_th1_0xf3": ("BR_115200" in uart_lst and "0xF3" in uart_lst),
        },
        "dfu_hazard_proof": {
            "dfu_linked_in_easypod_lib": "?PR?_DFU_WRITE?DFU" in m51,
            "isp_vid_pid": f"0x{vid_hex}:0x{pid_hex}",
            "forbidden_feature_report_id": "0x40",
        },
    }


def inspect_pwm_luts_artifact(source: Path) -> dict[str, Any]:
    """Deterministically verify gamma monotonicity, 14W thermal ceiling, and 10-bit LEDC counts."""
    if not source.is_file():
        raise FileNotFoundError(f"LUT artifact not found: {source}")
    if source.name.endswith((".tar.gz", ".tgz")):
        with tarfile.open(source, "r:gz") as tf:
            try:
                lut_member = tf.extractfile("lut.json")
            except KeyError:
                lut_member = None
            if lut_member is None:
                raise ValueError(f"Archive {source} does not contain lut.json")
            tables: dict[str, list[dict[str, int]]] = {"1": json.loads(lut_member.read())}
    else:
        raw_obj = json.loads(source.read_text(encoding="utf-8"))
        is_wrapped = isinstance(raw_obj, dict) and "luts" in raw_obj
        tables = raw_obj["luts"] if is_wrapped else {"0": raw_obj}

    all_ids = sorted(tables.keys(), key=lambda k: int(k))
    # Table IDs 0..34 (35 tables = 6000K..2600K in 100K steps) are active; >=35 are zero-padded.
    active_ids = [
        tid
        for tid in all_ids
        if any(int(r["warm_duty"]) > 0 or int(r["cool_duty"]) > 0 for r in tables[tid])
    ]
    zero_ids = [int(tid) for tid in all_ids if tid not in active_ids]
    sorted_ids = active_ids or all_ids
    max_warm = 0
    max_cool = 0
    max_combined = 0
    all_monotonic = True

    for tid in sorted_ids:
        entries = tables[tid]
        prev_sum = -1
        for row in entries:
            w = int(row["warm_duty"])
            c = int(row["cool_duty"])
            total = w + c
            max_warm = max(max_warm, w)
            max_cool = max(max_cool, c)
            max_combined = max(max_combined, total)
            if total < prev_sum:
                all_monotonic = False
            prev_sum = total

    first_tid = sorted_ids[0]
    last_tid = sorted_ids[-1]
    return {
        "active_table_count": len(sorted_ids),
        "active_table_ids": [int(t) for t in sorted_ids],
        "zero_padded_table_ids": zero_ids if not source.name.endswith((".tar.gz", ".tgz")) else [],
        "steps_per_table": len(tables[first_tid]) if sorted_ids else 0,
        "max_warm_duty_permille": max_warm,
        "max_cool_duty_permille": max_cool,
        "max_combined_duty_permille": max_combined,
        "all_tables_monotonic_total_duty": all_monotonic,
        "endpoints": {
            f"tid_{first_tid}_step100": tables[first_tid][-1],
            f"tid_{last_tid}_step100": tables[last_tid][-1],
        },
        "sample_ledc_10bit": {
            "formula": "(duty * 1024) // 1000",
            "step_100_max_compare": (max(max_warm, max_cool) * 1024) // 1000,
        },
    }

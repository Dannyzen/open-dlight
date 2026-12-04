"""ESP32 4 MiB factory flash partition-table inspector for hardware bring-up."""

from __future__ import annotations

import struct
from dataclasses import dataclass

PARTITION_TABLE_OFFSET = 0x8000
PARTITION_TABLE_MAX_LEN = 0xC00
ESP_PARTITION_MAGIC = b"\xaa\x50"
ESP_APP_DESC_MAGIC = (0xABCD5432).to_bytes(4, "little")
ESP_IMAGE_MAGIC = 0xE9


@dataclass(frozen=True, slots=True)
class EspAppMetadata:
    """Decoded ESP-IDF `esp_app_desc_t` structure embedded in app partitions."""

    offset: int
    project_name: str
    version: str
    idf_ver: str
    compile_date: str
    compile_time: str

    def to_dict(self) -> dict[str, str | int]:
        return {
            "offset_hex": f"0x{self.offset:06x}",
            "project_name": self.project_name,
            "version": self.version,
            "idf_ver": self.idf_ver,
            "compile_date": self.compile_date,
            "compile_time": self.compile_time,
        }


@dataclass(frozen=True, slots=True)
class EspPartition:
    """Decoded 32-byte entry from the ESP32 SPI flash partition table."""

    label: str
    part_type: int
    subtype: int
    offset: int
    size: int

    def to_dict(self) -> dict[str, str | int]:
        return {
            "label": self.label,
            "type": f"0x{self.part_type:02x}",
            "subtype": f"0x{self.subtype:02x}",
            "offset_hex": f"0x{self.offset:06x}",
            "size_bytes": self.size,
        }


def parse_esp32_partition_table(
    flash_image: bytes,
    *,
    table_offset: int = PARTITION_TABLE_OFFSET,
) -> list[EspPartition]:
    """Parse 32-byte ESP32 partition entries starting at `table_offset` (0x8000)."""
    if len(flash_image) < table_offset + 32:
        raise ValueError(
            f"Flash image ({len(flash_image)}B) smaller than partition offset 0x{table_offset:x}"
        )
    partitions: list[EspPartition] = []
    end = min(len(flash_image), table_offset + PARTITION_TABLE_MAX_LEN)
    for pos in range(table_offset, end - 31, 32):
        entry = flash_image[pos : pos + 32]
        if entry == b"\xff" * 32 or entry[:2] == b"\xeb\xeb":
            break
        if entry[:2] != ESP_PARTITION_MAGIC:
            break
        part_type = entry[2]
        subtype = entry[3]
        offset, size = struct.unpack_from("<II", entry, 4)
        raw_label = entry[12:28].split(b"\x00", 1)[0]
        label = raw_label.decode("utf-8", errors="replace")
        partitions.append(
            EspPartition(
                label=label,
                part_type=part_type,
                subtype=subtype,
                offset=offset,
                size=size,
            )
        )
    return partitions


def _c_str(buf: bytes) -> str:
    return buf.split(b"\x00", 1)[0].decode("utf-8", errors="replace")


def extract_esp_app_metadata(flash_image: bytes) -> EspAppMetadata | None:
    """Scan flash_image for ESP-IDF `esp_app_desc_t` (0xABCD5432) metadata."""
    idx = flash_image.find(ESP_APP_DESC_MAGIC)
    if idx < 0 or idx + 256 > len(flash_image):
        return None
    desc = flash_image[idx : idx + 256]
    return EspAppMetadata(
        offset=idx,
        version=_c_str(desc[16:48]),
        project_name=_c_str(desc[48:80]),
        compile_time=_c_str(desc[80:96]),
        compile_date=_c_str(desc[96:112]),
        idf_ver=_c_str(desc[112:144]),
    )

"""ESP32 4 MiB factory flash partition-table inspector for hardware bring-up."""

from __future__ import annotations

import struct
from dataclasses import dataclass

PARTITION_TABLE_OFFSET = 0x8000
PARTITION_TABLE_MAX_LEN = 0xC00
ESP_PARTITION_MAGIC = b"\xaa\x50"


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

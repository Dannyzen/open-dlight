# Hardware Electrical Isolation & ESP32 Bring-Up Guide (`GED7` / `2AVY2GED7`)

## 1. Critical `24V` + USB-C `VBUS` Backfeed Precaution

- **Lamp DC Input:** `24V ⎓ 1.2A` (`28.8W` brick) for a `14W` Warm/Cool LED engine plus downstream `5V` USB-C charging.
- **Observed USB Behavior:** With `24V` disconnected, host `5V` USB `VBUS` powers the internal logic rail directly (`0x18d1:0x800b` enumerates and answers `0x0701`–`0x0714`).
- **Rule:** Never connect both the `24V` barrel adapter and a direct un-isolated computer USB-C cable simultaneously until:
  1. **Unplugged USB-C Meter Test:** Unplug the computer, connect `24V` to the lamp, and plug a standalone USB-C voltmeter into the lamp base. If it lights up at `~5V` with no sink attached ("VBUS Hot"), hard `VBUS` backfeeding is present.
  2. **Galvanic Isolation (`ADuM3160` / `ADuM4160`):** Because the dLight runs at **USB 1.1 Full-Speed (`12 Mb/s`)**, a standard `ADuM3160` Full-Speed USB isolator provides complete `VBUS`, `GND`, `D+`, and `D-` galvanic isolation (disable/open the isolator's downstream `5V` DC-DC jumper when the lamp is powered by `24V`).

## 2. Division of Silicon Responsibilities & Radio Verification

Cross-referencing the **Megawin `MG84FL54BD` 113-page A4 Datasheet**, **Megawin `v1.41` DevKit (`EasyPOD_UART` v1.04 + Evaluation Stick Schematic v1.2)**, FCC `2AVY2GED7` (`2412–2462 MHz` 802.11b/g/n grant), `thekoma/dlight-homeassistant` (`_ged7._tcp.local.` mDNS), and live `0x55AA` + `usb-ota-probe` measurements proved:
- **Megawin `MG84FL54BD` (`16 KB` Flash, `832 B` RAM, 0 PWM, 0 Touch, 0 ADC) = Pure `EasyPOD_UART` Bridge (`bcdDevice = 0x0104`):** Bridges USB-C HID (`0x18d1:0x800b`, `EP1 IN` / `EP3 OUT` `32B/32B` Dual-Buffer FIFO) directly to `115200` baud `3.3V` UART (`P3.0/RXD`, `P3.1/TXD`). Megawin's reference circuit places a `1N5817` Schottky diode on `USB_VDD5` feeding the `3.3V` LDO (`VDD_IO = 3.3V` native). **Never send Feature Report `0x40`** (`DFU_Reset_To_ISP` jumps into `0x0E6A:0x030B` ISP loader).
- **Shielded `ESP32` Module (`ESP-IDF`, `User-Agent: ESP32 HTTP Client/1.0`, `MAC OUI 50:D2:13`):** Confirmed live via `open-dlight usb-ota-probe` (`0` bytes written) and `0x0752` (`esp_restart()`). The `ESP32` itself implements `0x55AA` over UART, external capacitive touch (`WTC401` SPI on `hw_rev 1.2` / `TK18` I²C on `hw_rev 1.3`), and the `35 × 100` 16-bit Warm/Cool `LEDC` PWM LUTs (`0..1000` duty), plus `_ged7._tcp.local.:80`, `TCP :3333`, `UDP :9478`, and Dual-OTA (`ota_0` / `ota_1`).
- **Safe Initial `4 MiB` Backup Round-Trip (`--rollback-after-backup`):**
  1. Stage `open_dlight_ged7.bin` into inactive `ota_1` via `open-dlight usb-ota` (only with explicit user consent).
  2. Immediately run `open-dlight wifi-backup --host <lamp-ip> --output ged7.dlight-backup.tar.gz --rollback-after-backup` to verify the `4 MiB` SHA-256 backup on disk and immediately `POST /api/rollback` back into 100% functional stock Google `v3.0.4` (`ota_0`) for offline GPIO pin extraction.

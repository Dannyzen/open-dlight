# ADR-0002: Keep Stock Megawin `MG84FL54BD` (`EasyPOD_UART` v1.04) untouched as USB-HID-to-UART Bridge

- **Status:** Accepted (Updated with Megawin `MG84FL54BD` A4 Datasheet + DevKit `v1.41` Proof)

## Context
Cross-referencing the official **Megawin `MG84FL54BD` 113-page A4 Datasheet**, **Megawin `MG84FL54B` Development Kit `v1.41`** (`EasyPOD.LIB v1.04`, `Reference Design/(1) EasyPOD_UART/FW_SampleCode`, `DFU/(1) SourceCode/DFUDlg.cpp`), and live hardware probes on `GLAMP001` (`swVersion: 3.0.4`, `hwVersion: 1.2`, FCC ID `2AVY2GED7`) establishes the exact division of silicon:

1. **Megawin `MG84FL54BD` (8051 Full-Speed USB MCU = Pure Transparent `EasyPOD_UART` Bridge):**
   - Per the Megawin datasheet, `MG84FL54BD` has **`16 KB` Flash (`0x0000..0x3FFF`)**, **`832 B` total RAM (`256 B` IRAM + `576 B` XRAM)**, **zero hardware PWM channels**, **zero ADC channels**, and **zero capacitive-touch hardware**.
   - Its USB descriptors (`bcdUSB = 0x0110`, `bMaxPacketSize0 = 8`, `bcdDevice = 0x0104`, Consumer Control `0x0C:0x01`, `EP1 IN 0x81`, `EP3 OUT 0x03`, Report IDs `0x01..0x3F` + Feature Report `0x40`) match Megawin's **`EasyPOD_UART` (`EasyPOD.LIB v1.04`)** reference firmware field-for-field (with Google `VID=0x18D1, PID=0x800B`).
   - `EP3 OUT` operates in Dual Buffer Mode (`RXDBM=1`, two `32 B` ping-pong FIFO banks, Datasheet Table 19-3 p.89) while `UART_Send_Data_To_Device()` busy-polls `SBUF` at `115200` baud (`P3.0/RXD`, `P3.1/TXD`, `12 MHz` crystal `+0.16%` error) before setting `RXFFRC`—explaining why `16 B` HID chunks spaced by `8 ms` achieve `0%` byte loss.
   - **Critical Hazard Guard:** `EasyPOD.LIB` hooks HID **Feature Report `0x40`** (`DFU_Reset_To_ISP` -> `ISPCR = SWBS | MISPF | SWRST`) to enter Megawin's `2 KB` USB DFU ISP bootloader (`0x0E6A:0x030B`), and AP-memory readback is hardware-locked (`LOCK` bit). Host code must **never** transmit Report ID `0x40`.

2. **Shielded `ESP32` Module (`ESP-IDF`, `ESP32 HTTP Client/1.0`, `MAC OUI 50:D2:13`):**
   - Verified live via `open-dlight usb-ota-probe` (`User-Agent: ESP32 HTTP Client/1.0`) and `0x0752` (`esp_restart()` -> `seq` resets to `0x01` in `1.74s` -> Wi-Fi DHCP IP on `0x0742` in `~4.9s`).
   - Owns **all** application logic: `0x55AA` UART framing, external capacitive touch controllers (`WTC401` SPI on `hw_rev 1.2` / `TK18` I²C on `hw_rev 1.3`), the **`35 × 100` 16-bit Warm/Cool `LEDC` PWM LUTs (`14,000 B`)**, mDNS (`_ged7._tcp.local.:80`), `TCP :3333`, `UDP :9478`, local HTTP `:80`, and Dual-OTA (`ota_0` / `ota_1`).

## Decision
1. Leave the stock `MG84FL54BD` (`EasyPOD_UART`) untouched and hard-block Report ID `0x40` in every Python and WebHID transport.
2. For initial `ota_1` GPIO discovery (before `ota_1` knows the board's `ESP32` UART/Touch/LEDC pin numbers), run `open-dlight wifi-backup --rollback-after-backup` purely over Wi-Fi HTTP (`:3380`) so the lamp streams a SHA-256 verified `4 MiB` factory backup and immediately rolls back (`POST /api/rollback`) to 100% functional stock Google `v3.0.4` (`ota_0`) while we extract exact GPIO assignments offline from the dumped `ota_0` binary.

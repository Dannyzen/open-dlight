# Google `dLight` (`GED7` / `GLAMP001`) Verified ESP32 Pinout & Flash Map

Extracted non-destructively from stock `Google_Lamp` (`swVersion: 3.0.4`, `ESP-IDF v4.3.2`, `app_hal.c` / `hsw_touch_wtc401.c` / `hsw_touch_tk18`) via `open-dlight` Dual-OTA `ota_1` `4 MiB` SPI flash readback (`--rollback-after-backup`).

---

## 1. Factory `4 MiB` (`40 MHz` `DIO`) SPI Flash Partition Table (`0x008000`)

| Label | Type | Subtype | Offset | Size | Purpose |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `sec_cert` | `0x3F` | `0x00` | `0x00D000` | `12 KiB` (`0x003000`) | Device TLS certificate / key material |
| `nvs` | `0x01` | `0x02` | `0x010000` | `24 KiB` (`0x006000`) | Wi-Fi credentials (`nvs.net80211`), `lamp_cfg` (`cur_state`, `ct_0..ct_34` LUT overrides) |
| `otadata` | `0x01` | `0x00` | `0x016000` | `8 KiB` (`0x002000`) | Dual-OTA active boot slot selector (`ota_0` ↔ `ota_1`) |
| `phy_init` | `0x01` | `0x01` | `0x018000` | `4 KiB` (`0x001000`) | ESP32 2.4 GHz RF calibration |
| `ota_0` | `0x00` | `0x10` | `0x020000` | `1,600 KiB` (`0x190000`) | Stock `Google_Lamp` (`v3.0.4`, `ESP-IDF v4.3.2`) |
| `ota_1` | `0x00` | `0x11` | `0x1B0000` | `1,600 KiB` (`0x190000`) | Secondary Dual-OTA application slot (`open_dlight_ged7`) |
| `factory_nvs` | `0x01` | `0x02` | `0x340000` | `24 KiB` (`0x006000`) | Read-only factory identity (`google_cfg`: `GL_SN`, `GL_MAC`, `GL_DID`, `GL_PIN`, `GLampQRCode`) |
| `nvs_keys` | `0x01` | `0x04` | `0x346000` | `4 KiB` (`0x001000`) | NVS encryption key partition |

> **MAC OUI Note:** The physical silicon inside the shielded module is a genuine **Espressif `ESP32` (`Chip ID 0`)**; at boot, stock `Google_Lamp` reads `GL_MAC` (`50:D2:13:xx:xx:xx`, CviLux OUI) from `factory_nvs` (`get_factory_Custom_Mac`) and overrides the base MAC in software.

---

## 2. Verified `ESP32` GPIO Assignment (`hwVersion 1.2` & `1.3`)

| Subsystem | ESP32 GPIO | Direction / Peripheral | Function |
| :--- | :--- | :--- | :--- |
| **USB-C Bridge (`MG84FL54BD` `EasyPOD_UART`)** | **`GPIO 18`** | `UART_NUM_1` `TXD` (`115200` 8N1) | `0x55AA` serial TX → `MG84FL54BD` `P3.0/RXD` (pin 10) |
| **USB-C Bridge (`MG84FL54BD` `EasyPOD_UART`)** | **`GPIO 5`** | `UART_NUM_1` `RXD` (`115200` 8N1) | `0x55AA` serial RX ← `MG84FL54BD` `P3.1/TXD` (pin 11) |
| **Cool White LED (`6000K`)** | **`GPIO 32`** | `LEDC` High-Speed `Timer 0`, `Ch 0` | **`20 kHz`**, `10-bit` (`0..1023`, scaled from `0..1000` LUT) |
| **Warm White LED (`2600K`)** | **`GPIO 33`** | `LEDC` High-Speed `Timer 0`, `Ch 1` | **`20 kHz`**, `10-bit` (`0..1023`, scaled from `0..1000` LUT) |
| **LED Driver Gate / Mute** | **`GPIO 15`** | Digital Output | Driven `1` during init, then `0` (active-low enable) after LEDC start |
| **Pinhole Reset / DFU Button** | **`GPIO 13`** | Input (active-low `0`) | `100 ms` = DFU callback, `3000 ms` = Factory Reset callback |
| **Status / Indicator Outputs** | **`GPIO 23`**, **`GPIO 2`** | Digital Output | Status indicator GPIOs (`GPIO 23` active-low, `GPIO 2` active-high) |
| **Board Revision Strapping** | **`GPIO 4, 19, 21, 22`** | Input (pull-up) | `(GPIO4<<3 \| GPIO19<<2 \| GPIO21<<1 \| GPIO22)`: `0x0` = `hwVersion 1.2`, `0x3` = `hwVersion 1.3` |
| **Touch Auto-Detect (`WTC401` Rev `1.2`)** | **`GPIO 27, 14, 12`** | `SPI2_HOST` (`HSPI`, Mode 3, `1 MHz`) | `MOSI = GPIO 27`, `MISO = GPIO 14`, `SCLK = GPIO 12` |
| **Touch ChipSelect & IRQ (`WTC401` Rev `1.2`)** | **`GPIO 26, 25, 34, 35`** | `CS0=26, CS1=25` / `INT0=34, INT1=35` | Dual Wincom `WTC401` capacitive touch controllers (`slider_max = 120`) |
| **Touch Alt Bus (`TK18` Rev `1.3` C2PC)** | **`GPIO 14, 27, 25`** | Software/HW I²C + IRQ | `SDA = GPIO 14`, `SCL = GPIO 27`, `INT = GPIO 25` (`slider_max = 130`) |

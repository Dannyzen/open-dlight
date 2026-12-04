# ADR-0003: Mandatory SHA-256 Verified `4 MiB` Factory Backup Before Flash

- **Status:** Accepted

## Context
Every Google dLight stores unique per-unit factory data (`serial`, `deviceId`, Wi-Fi MAC, calibration LUTs, and original Google Home credentials) in its `4 MiB` ESP32 SPI flash. Open-source contributors must always be able to return their lamp to 100% stock factory behavior.

## Decision
1. **Path A — Hardware Bootloader (`esptool` / `esptool-js` WebSerial):** Both `open-dlight` hardware installers (`py/src/open_dlight/installer.py` and `web/src/installer_workflow.ts`) are **fail-closed**: zero flash erase or write commands can execute until a `4,194,304`-byte (`4 MiB`) factory image has been read, persisted to disk/download, and re-verified by SHA-256 and MAC address.
2. **Path B — Screwdriver-Free USB Dual-OTA (`0x0741` `"commandType": "UPDATE"`):**
   - Stock `v3.0.4` firmware writes OTA updates **exclusively to the inactive `ota_1` slot**, leaving the bootloader, partition table, `nvs` calibration, and stock Google `ota_0` firmware 100% intact in SPI flash.
   - `UsbOtaServer` validates the `0xE9` ESP-IDF image magic and `esp_app_desc_t` descriptor and requires explicit user consent before serving a single byte.
   - Every `open-dlight` ESP32 image starts `OtaRollbackGuard` (`60,000 ms` deadman timer) on boot: unless explicitly confirmed over RPC after verifying Wi-Fi reachability and dumping the untouched `4 MiB` flash (`0x000000..0x400000`, including stock `ota_0`) back to a verified `.dlight-backup.tar.gz`, it automatically calls `esp_ota_set_boot_partition()` back to stock `ota_0` and restarts.

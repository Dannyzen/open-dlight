# ADR-0003: Mandatory SHA-256 Verified `4 MiB` Factory Backup Before Flash

- **Status:** Accepted

## Context
Every Google dLight stores unique per-unit factory data (`serial`, `deviceId`, Wi-Fi MAC, calibration LUTs, and original Google Home credentials) in its `4 MiB` ESP32 SPI flash. Open-source contributors must always be able to return their lamp to 100% stock factory behavior.

## Decision
Both `open-dlight` installers (`py/src/open_dlight/installer.py` and `web/src/installer_workflow.ts`) are **fail-closed**: zero flash erase or write commands can execute until a `4,194,304`-byte (`4 MiB`) factory image has been read, persisted to disk/download, and re-verified by SHA-256 and MAC address.

# Security & Hardware Safety Policy

## Supported Versions

| Version | Supported |
| ------- | --------- |
| `0.5.x` | Yes |
| `< 0.5` | Upgrade via `open-dlight wifi-ota` or `open-dlight usb-ota` |

## Reporting a Vulnerability

Please report security or hardware-safety vulnerabilities privately via [GitHub Security Advisories](https://github.com/Dannyzen/open-dlight/security/advisories/new) rather than opening a public issue with exploit details. Include:

- Affected component (`targets/esp32_ged7`, `modules/`, `rust/`, `py/`, or `web/`)
- Steps or packet capture reproducing the issue
- Potential electrical, thermal, or network impact

## Critical Safety Boundaries Enforced by Design

1. **HID DFU Block (`0x40`):** Both `py/src/open_dlight/codec.py` and `web/src/codec.ts` fail-closed if any caller attempts to construct or transmit HID Feature Report `0x40` (`MG84FL54BD` ISP DFU trigger).
2. **`14W` Constant-Power Thermal Cap:** Both the C++20 lighting engine (`modules/lighting_engine/`) and `#![no_std]` Rust kernel core (`rust/dlight_pw_kernel_core/`) clamp `warm_permille + cool_permille <= 1050` and `10-bit` `LEDC` duty `<= 1023` before touching `GPIO 32` / `GPIO 33`.
3. **Dual-OTA Rollback & Pinhole Escape Hatch:** `open_dlight_ged7` stages updates exclusively into inactive OTA slots (never overwriting stock `ota_0` by default), arms a `60s` `OtaRollbackGuard` on `ESP_OTA_IMG_PENDING_VERIFY` boots, and honours a `3-second` physical `GPIO 13` pinhole hold to roll back to factory `ota_0` without Wi-Fi or a computer.
4. **Secret Redaction & Zero Cloud Telemetry:** `open_dlight` opens zero outbound internet connections from the `ESP32`. `factory_nvs` (`GL_DID`, `GL_MAC`) is read locally in RAM solely to authenticate LAN-local Google Home Nest hub commands (`TCP :3333` / `UDP :9478`), and MCP/CLI status outputs strip raw `deviceId` pairing tokens by default.

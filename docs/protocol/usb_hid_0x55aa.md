# Google dLight (`0x18d1:0x800b`) `0x55AA` USB HID Wire Specification

## 1. USB Enumeration & HID Descriptor

- **Vendor / Product ID:** `0x18d1` (Google Inc.) / `0x800b` (`dLight`)
- **Device Version (`bcdDevice`):** `0x0104`
- **USB Speed:** USB 1.1 Full-Speed (`12 Mb/s`), `bMaxPacketSize0 = 8`
- **Interface 0:** `bInterfaceClass = 0x03` (HID), `UsagePage = 0x0C` (Consumer), `Usage = 0x01` (Consumer Control), 2 interrupt endpoints (`1 ms` interval)
- **Report IDs `0x01..0x3F` (`1..63`):** Symmetric `Input` (`81 02`) and `Output` (`91 02`) byte-array reports where `ReportID == payload_byte_length`. This implements a variable-length serial byte-stream over 64-byte HID interrupt transfers without zero-padding ambiguity.
- **Report ID `0x40` (`64`):** 7-byte `Feature` report (`b1 02`). **WARNING — NEVER SEND `SET_REPORT(Feature, 0x40)`:** Per Megawin's `EasyPOD.LIB v1.04` & `USB DFU User Manual v1.11`, writing Feature Report `0x40` triggers `DFU_Reset_To_ISP` (`ISPCR = SWBS | MISPF | SWRST`), jumping the `MG84FL54BD` into its `2 KB` USB DFU ISP bootloader (`0x0E6A:0x030B`). Both `open-dlight` Python and WebHID transports fail closed (`ValueError` / `RangeError`) if Report ID `0x40` is ever requested.

## 2. Binary Frame Layout

```text
Offset  Size   Field
0..1    2 B    Sync Header: 0x55 0xAA
2..3    2 B    Tail Length (uint16 BE): number of bytes following offset 3 (5..1024)
4..5    2 B    Opcode (uint16 BE): 0x07XX command / event identifier
6..N    var    Payload (Tail Length - 5 bytes)
N+1     1 B    Sequence Counter (uint8)
N+2..3  2 B    CRC-16/XMODEM (poly=0x1021, init=0x0000, big-endian, no reflection) over bytes 0..N+1
```

## 3. Verified `0x07XX` Command & Event Table

| Opcode | Direction | Payload | Sequence Behavior | Description |
| :--- | :--- | :--- | :--- | :--- |
| `0x0700` | Host → Lamp | `0 B` | Echoed in `0x07AC` | Ping / No-op |
| `0x0701` | Host ↔ Lamp | Req `0 B`, Resp `67 B` | Echoed in `0x0701` | `GET_DEVICE_INFO`: 7-byte FW/HW header + 6 length-prefixed UTF-8 strings (`model`, `serial`, `manufacturer`, `softap_id`, `local_device_id` [redact in public logs!], `mac_address`) |
| `0x0710` | Host → Lamp | `[power, temp, bright]` (`3 B`) | Echoed in `0x07AC` | `SET_LIGHT_STATE`: Atomic update (`power` `0`/`1`, `temp` `0..100` where `0 = 6000K Cool` and `100 = 2600K Warm`, `bright` `0..100`). **Off-safe:** setting `power=0` updates staged `temp`/`bright` without turning LEDs on |
| `0x0711` | Host ↔ Lamp | Req `0 B`, Resp `3 B` | Echoed in `0x0711` | `GET_LIGHT_STATE`: Returns `[power, temp, bright]` |
| `0x0712` | Lamp → Host | `[power, temp, bright]` (`3 B`) | Device rolling `seq` | `EVENT_LIGHT_STATE`: Spontaneous push frame emitted on physical touch-bar input |
| `0x0713` | Host → Lamp | `table_id` + `100 × (u16, u16)` (`401 B`) | Echoed in `0x07AC` | `SET_PWM_LUT`: Stages 100-step big-endian Warm/Cool 16-bit duty table (`table_id` `0..34` = `6000K → 2600K` in `100K` steps). **Must pace multi-report TX at `<= 16 B` per HID report (`8 ms` gap) to avoid overflowing the Megawin 8051's 32-byte UART bridge FIFO!** |
| `0x0714` | Host ↔ Lamp | Req `1 B` (`table_id`), Resp `401 B` | `0x07AC` echoes `seq`, then `0x0714` uses device rolling `seq` | `GET_PWM_LUT`: Reads 100-step big-endian Warm/Cool 16-bit duty table (`0..34`) |
| `0x0715` | Host → Lamp | `0 B` | Echoed in `0x07AC` | `COMMIT_PWM_LUT`: Persists staged `0x0713` LUT updates to non-volatile storage |
| `0x0730` | Host ↔ Lamp | Req `0 B`, Resp `13 B` | Echoed in `0x0730` | `GET_TOUCH_CONFIG`: Returns Megawin capacitive slider/button sensitivity parameters (`01 00 64 00 78 00 1f 00 1f 00 1f 0f 00`, aliased on `0x076E` and `0x07F2`) |
| `0x0741` | Host → Lamp | `u16_be_len` + UTF-8 JSON | `0x07AC` ACK + `0x0742` echo + `0x0742` reply | `SEND_ESP32_JSON`: Tunnels JSON commands (`QUERY_DEVICE_INFO`, `QUERY_DEVICE_STATES`, `EXECUTE`, `SSID_CONNECT`, and Dual-OTA `UPDATE`) directly into the internal ESP32 over `5V` USB power alone! Correlate replies by `commandId` + `"status"` (`ADR-0001`) |
| `0x0742` | Lamp → Host | `u16_be_len` + UTF-8 JSON/log | Device rolling `seq` | `ESP32_JSON_OR_LOG`: Streams `0x0741` echoes/responses, live LAN JSON commands, and async ESP32 status events (`"Connected with IP Address: <ip>"`) |
| `0x0750` | Host → Lamp | `0 B` | Echoed in `0x07AC` | `START_TELEMETRY`: Starts periodic `2.0s` `0x0751` telemetry stream (`7 B` payload) |
| `0x0751` | Lamp → Host | `7 B` (`01 00 00 00 00 08 00`) | Device rolling `seq` | `EVENT_TELEMETRY`: Periodic `2.0s` status frame enabled by `0x0750` |
| `0x0752` | Host → Lamp | `0 B` | Immediate `esp_restart()` (no `0x07AC`!) | `REBOOT_ESP32`: Immediately reboots the internal ESP32 (`~1.74s` to `seq=1` `0x0712` + `seq=2` `0x0730`, `~4.9s` to `seq=3` `0x0742` DHCP IP event) |
| `0x0753` | Host → Lamp | `0 B` | Echoed in `0x07AC` | No-op / Stop telemetry |
| `0x07AC` | Lamp → Host | `0 B` | Echoes request `seq` | `ACK` |

## 4. USB-to-ESP32 JSON Tunnel (`0x0741` / `0x0742`) & Screwdriver-Free Dual-OTA (`UPDATE`)

All 256 opcodes in `0x0700..0x07FF` were characterized against live `GLAMP001` (`swVersion: 3.0.4`, `hwVersion: 1.2`) hardware on `5V` USB power (`24V` brick disconnected):

1. **Zero-SoftAP Provisioning (`SSID_CONNECT`):** Reading `0x0701` yields `local_device_id` (`strings[4]`). Sending `{"commandId":"...","deviceId":"<local_device_id>","commandType":"SSID_CONNECT","ssid":"...","password":"..."}` on `0x0741` provisions Wi-Fi over USB without factory-resetting or joining the `GLAMP_XXXXXXXX` SoftAP, and `0x0742` emits `"Connected with IP Address: <ip>"`.
2. **First-Party Dual-OTA Trigger (`UPDATE`):** Sending `{"commandId":"...","deviceId":"<local_device_id>","commandType":"UPDATE","url":"http://<host>:<port>/app.bin"}` returns `{"status":"SUCCESS","swVersion":"3.0.4"}` and triggers an ESP-IDF Dual-OTA download into the inactive `ota_1` slot while leaving the stock Google `ota_0` partition, bootloader, and `nvs` untouched.

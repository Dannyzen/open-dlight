# Hardware Electrical Isolation & ESP32 Bring-Up Guide (`GED7` / `2AVY2GED7`)

## 1. Critical `24V` + USB-C `VBUS` Backfeed Precaution

- **Lamp DC Input:** `24V ⎓ 1.2A` (`28.8W` brick) for a `14W` Warm/Cool LED engine plus downstream `5V` USB-C charging.
- **Observed USB Behavior:** With `24V` disconnected, host `5V` USB `VBUS` powers the internal logic rail directly (`0x18d1:0x800b` enumerates and answers `0x0701`–`0x0714`).
- **Rule:** Never connect both the `24V` barrel adapter and a direct un-isolated computer USB-C cable simultaneously until:
  1. **Unplugged USB-C Meter Test:** Unplug the computer, connect `24V` to the lamp, and plug a standalone USB-C voltmeter into the lamp base. If it lights up at `~5V` with no sink attached ("VBUS Hot"), hard `VBUS` backfeeding is present.
  2. **Galvanic Isolation (`ADuM3160` / `ADuM4160`):** Because the dLight runs at **USB 1.1 Full-Speed (`12 Mb/s`)**, a standard `ADuM3160` Full-Speed USB isolator provides complete `VBUS`, `GND`, `D+`, and `D-` galvanic isolation (disable/open the isolator's downstream `5V` DC-DC jumper when the lamp is powered by `24V`).

## 2. Division of Silicon Responsibilities & Radio Verification (`Beads dl-b2c.2`)

Cross-referencing FCC `2AVY2GED7` (`2412–2462 MHz` 802.11b/g/n grant, no BLE grant), `thekoma/dlight-homeassistant` (`_ged7._tcp.local.` mDNS), and our live `0x55AA` USB measurements proved:
- **Megawin `MG84FL54BD` (8051 USB MCU) owns LED PWM + Touch + USB:** Stays enumerated and responsive (`0x0710`–`0x0715`, `0x0730`) across a full `0x0750` radio reboot (`~3.6s`), and stores the **35 × 100-step 16-bit `(warm, cool)` PWM LUTs (`0..1000` duty)**.
- **Inter-Chip Bus = UART:** Proven by the `32`-byte Megawin bridge FIFO boundary (solved with `16 B` / `8 ms` HID report pacing) and async `0x0742` status strings (`"Connected with IP Address: ..."`).
- **Shielded Radio Module (`MAC OUI 50:D2:13` = CviLux Corp.):** Before serving any OTA image or soldering to debug pads:
  1. **Zero-Screwdriver Software Fingerprint (`0` bytes written):** Run `uv run open-dlight usb-ota-probe --advertise-host <shared-lan-ip>` to inspect the outbound HTTP `User-Agent` (`ESP32 HTTP Client/1.0` = Espressif ESP-IDF with custom CviLux eFuse MAC vs `lwIP`/`Ameba` = Realtek `RTL8720`). `UsbOtaServer` hard-blocks (`HTTP 403`) serving `0xE9` ESP-IDF binaries unless `detected_radio_sdk == "esp-idf"`.
  2. **Hardware Backup Checklist (if opening base):** Disconnect `24V` mains adapter completely, photograph PCB revision & shielded module markings, and capture a SHA-256 verified `4 MiB` flash dump before writing a single sector.

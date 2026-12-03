# Hardware Electrical Isolation & ESP32 Bring-Up Guide (`GED7` / `2AVY2GED7`)

## 1. Critical `24V` + USB-C `VBUS` Backfeed Precaution

- **Lamp DC Input:** `24V ⎓ 1.2A` (`28.8W` brick) for a `14W` Warm/Cool LED engine plus downstream `5V` USB-C charging.
- **Observed USB Behavior:** With `24V` disconnected, host `5V` USB `VBUS` powers the internal logic rail directly (`0x18d1:0x800b` enumerates and answers `0x0701`–`0x0714`).
- **Rule:** Never connect both the `24V` barrel adapter and a direct un-isolated computer USB-C cable simultaneously until:
  1. **Unplugged USB-C Meter Test:** Unplug the computer, connect `24V` to the lamp, and plug a standalone USB-C voltmeter into the lamp base. If it lights up at `~5V` with no sink attached ("VBUS Hot"), hard `VBUS` backfeeding is present.
  2. **Galvanic Isolation (`ADuM3160` / `ADuM4160`):** Because the dLight runs at **USB 1.1 Full-Speed (`12 Mb/s`)**, a standard `ADuM3160` Full-Speed USB isolator provides complete `VBUS`, `GND`, `D+`, and `D-` galvanic isolation (disable/open the isolator's downstream `5V` DC-DC jumper when the lamp is powered by `24V`).

## 2. Non-Destructive ESP32 Bring-Up Checklist (`Beads dl-b2c.2`)

1. Disconnect `24V` mains adapter completely.
2. Connect a `3.3V` USB-UART adapter (`GND`, `TX`, `RX`, `IO0` bootstrap) to the internal ESP32 module pads.
3. Capture and cryptographically verify the mandatory `4 MiB` factory backup before erasing a single sector:
   ```sh
   esptool.py --chip esp32 read_flash 0x000000 0x400000 ged7_stock_4mb.bin
   cd py && uv run open-dlight analyze-dump ../ged7_stock_4mb.bin
   ```
4. Record the ESP32 GPIO pins for Warm PWM, Cool PWM, and the internal Megawin `MG84FL54BD` `0x55AA` bus in `targets/esp32_ged7/main/esp32_main.cc`.

# ADR-0002: Keep Stock Megawin `MG84FL54BD` as Touch & USB-C Co-Processor

- **Status:** Accepted

## Context
The Google dLight (`GED7`, FCC ID `2AVY2GED7`, HCC Teletron / Foxconn, granted Sep 29, 2021 + Nov 23, 2021 C2PC for `2412–2462 MHz` 802.11b/g/n) splits duties across two chips:
1. **Megawin `MG84FL54BD` (8051 Full-Speed USB MCU):** Empirically proven on live hardware to own **all three** wired/analog peripherals—USB-C HID (`0x18d1:0x800b`), capacitive touch sensing (`0x0712` / `0x0730`), AND the **16-bit Warm/Cool LED PWM drivers** (`35 × 100` LUT tables `0x0713`–`0x0715`, `0..1000` duty), staying online continuously even while the Wi-Fi radio MCU reboots (`0x0750`).
2. **Shielded `2.4 GHz` Wi-Fi Radio Module (`MAC OUI 50:D2:13` = CviLux Corp.):** Connected to the Megawin `MG84FL54BD` over a `32`-byte FIFO **UART** bridge (`0x0741` / `0x0742`), running `swVersion: 3.0.4` (`TCP :3333`, `UDP :9478`, mDNS `_ged7._tcp.local.`, and HTTP OTA `UPDATE`). Note that `50:D2:13` is a CviLux IEEE OUI (either custom-MAC eFuse on ESP32/ESP-IDF or an ODM Wi-Fi SoC such as Realtek Ameba); `open-dlight usb-ota-probe` fingerprints the HTTP `User-Agent` non-destructively before any OTA binary is served.

## Decision
Leave the stock Megawin `MG84FL54BD` untouched as the dedicated USB-C HID, capacitive touch, and 16-bit LED PWM co-processor, and keep `open-dlight`'s Pigweed C++20 core (`modules/megawin_codec`, `modules/lighting_engine`, `modules/rpc_service`) 100% MCU-agnostic so it compiles cleanly across both `@pigweed` Xtensa (`ESP32`) and ARM Cortex-M (`RTL8720`/Ameba) toolchains once `usb-ota-probe` or PCB inspection confirms the shielded module's silicon.

# ADR-0002: Keep Stock Megawin `MG84FL54BD` as Touch & USB-C Co-Processor

- **Status:** Accepted

## Context
The Google dLight splits duties across a **Megawin `MG84FL54BD`** (8051 MCU handling capacitive touch sliders and USB-C `0x18d1:0x800b` HID) and an **ESP32** SoC (handling Wi-Fi, dormant BLE silicon, and application control). Re-implementing capacitive touch slider sensing and custom 8051 USB registers would add high bricking risk and require proprietary 8051 ICP hardware.

## Decision
Leave the stock Megawin `MG84FL54BD` untouched as a dedicated front-panel touch & USB-C HID co-processor, and run open **Pigweed (`pw_system` / `pw_rpc`)** firmware on the **ESP32**, communicating across the internal PCB bus via our zero-heap C++20 `modules/megawin_codec` library.

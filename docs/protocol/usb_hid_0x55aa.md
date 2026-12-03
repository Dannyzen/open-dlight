# Google dLight (`0x18d1:0x800b`) `0x55AA` USB HID Wire Specification

## 1. USB Enumeration & HID Descriptor

- **Vendor / Product ID:** `0x18d1` (Google Inc.) / `0x800b` (`dLight`)
- **Device Version (`bcdDevice`):** `0x0104`
- **USB Speed:** USB 1.1 Full-Speed (`12 Mb/s`), `bMaxPacketSize0 = 8`
- **Interface 0:** `bInterfaceClass = 0x03` (HID), `UsagePage = 0x0C` (Consumer), `Usage = 0x01` (Consumer Control), 2 interrupt endpoints (`1 ms` interval)
- **Report IDs `0x01..0x3F` (`1..63`):** Symmetric `Input` (`81 02`) and `Output` (`91 02`) byte-array reports where `ReportID == payload_byte_length`. This implements a variable-length serial byte-stream over 64-byte HID interrupt transfers without zero-padding ambiguity.
- **Report ID `0x40` (`64`):** 7-byte `Feature` report (`b1 02`); `GET_REPORT` echoes the 8-byte EP0 setup buffer (`a1 01 40 03 00 00 08 00`).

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
| `0x0701` | Host ↔ Lamp | Req `0 B`, Resp `67 B` | Echoed in `0x0701` | `GET_DEVICE_INFO`: 7-byte FW/HW header + 6 length-prefixed UTF-8 strings (`model`, `serial`, `manufacturer`, `device_id`, `pairing_token` [redact!], `mac_address`) |
| `0x0710` | Host → Lamp | `[power, temp, bright]` (`3 B`) | Echoed in `0x07AC` | `SET_LIGHT_STATE`: Atomic update (`power` `0`/`1`, `temp` `0..100` where `0 = 6000K Cool` and `100 = 2600K Warm`, `bright` `0..100`). **Off-safe:** setting `power=0` updates staged `temp`/`bright` without turning LEDs on |
| `0x0711` | Host ↔ Lamp | Req `0 B`, Resp `3 B` | Echoed in `0x0711` | `GET_LIGHT_STATE`: Returns `[power, temp, bright]` |
| `0x0712` | Lamp → Host | `[power, temp, bright]` (`3 B`) | Device rolling `seq` | `EVENT_LIGHT_STATE`: Spontaneous push frame emitted on physical touch-bar input |
| `0x0713` | Host → Lamp | `table_id` + `100 × (u16, u16)` (`401 B`) | Echoed in `0x07AC` | `SET_PWM_LUT`: Stages 100-step big-endian Warm/Cool 16-bit duty table (`table_id` `0..34` = `6000K → 2600K` in `100K` steps). **Must pace multi-report TX at `<= 16 B` per HID report (`4 ms` gap) to avoid overflowing the Megawin 8051's 32-byte UART bridge FIFO!** |
| `0x0714` | Host ↔ Lamp | Req `1 B` (`table_id`), Resp `401 B` | `0x07AC` echoes `seq`, then `0x0714` uses device rolling `seq` | `GET_PWM_LUT`: Reads 100-step big-endian Warm/Cool 16-bit duty table (`0..34`) |
| `0x0715` | Host → Lamp | `0 B` | Echoed in `0x07AC` | `COMMIT_PWM_LUT`: Persists staged `0x0713` LUT updates to non-volatile storage |
| `0x0730` | Host ↔ Lamp | Req `0 B`, Resp `13 B` | Echoed in `0x0730` | `GET_TOUCH_CONFIG`: Returns Megawin capacitive slider/button sensitivity parameters (`01 00 64 00 78 00 1f 00 1f 00 1f 0f 00`) |
| `0x07AC` | Lamp → Host | `0 B` | Echoes request `seq` | `ACK` |

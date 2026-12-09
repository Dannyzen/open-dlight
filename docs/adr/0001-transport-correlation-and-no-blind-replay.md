# ADR-0001: Transport Request Correlation and No Blind Byte Replay

- **Status:** Accepted

## Context
Stock LAN TCP (`:3333`) requests are unframed UTF-8 JSON without reliable `commandId` response correlation (documented in `irishsmurf/dlight-client` ADR-0001). Blindly replaying written TCP bytes inside a connection pool risks duplicate hardware actuation. Conversely, the USB HID `0x55AA` protocol echoes an 8-bit `seq` on `0x0701`, `0x0711`, and `0x07AC` (while `0x0714` emits `0x07AC` with echoed `seq` followed by `0x0714` with the lamp's rolling `seq`), and Pigweed `pw_rpc` provides full `call_id` correlation over `pw_hdlc`.

## Decision
1. Transport layers never blindly replay written command bytes on read failures.
2. USB HID requests correlate against `(expect_opcode, sent_seq)` by default, with explicit `match_seq=False` only for multi-frame device-sequenced responses (`0x0714`).
3. On standalone Pigweed ESP32 firmware, host/LAN requests run over HTTP JSON (`:3380`), Google Home TCP (`:3333`) with strict `commandId` + `deviceId` verification, and `pw_protobuf` (`proto/dlight/v1/dlight.proto`) schemas.

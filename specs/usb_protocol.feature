Feature: Google dLight 0x55AA USB HID Byte-Stream Protocol
  As a host application or ESP32 Pigweed firmware communicating with the Megawin MG84FL54BD
  I need deterministic, CRC-verified framing, off-safe state staging, and secret redaction
  So that stock lamps and Pigweed-upgraded lamps operate reliably without stock TCP pitfalls.

  Scenario: Reassembling fragmented variable-length HID Input Reports (IDs 0x01..0x3F)
    Given a fresh 0x55AA stream decoder
    When fragmented HID chunks arrive carrying two 12-byte 0x0712 frames
    Then the decoder emits 2 frames with crc_valid equal to true
    And frame 1 reports power ON, color_temp_raw 70, brightness 13, and seq 0x43
    And frame 2 reports power OFF, color_temp_raw 70, brightness 13, and seq 0x44

  Scenario: Resynchronizing cleanly past corrupted leading stream bytes
    Given a fresh 0x55AA stream decoder
    When arbitrary non-frame bytes and a false 0x55AA header precede a valid 0x0712 frame
    Then the decoder counts the discarded resync bytes without raising an exception
    And emits the subsequent valid 0x0712 frame intact

  Scenario: Staging warmth and brightness while keeping the lamp OFF (fixing stock TCP bug)
    Given a lamp currently reporting power OFF, color_temp_raw 70, and brightness 80
    When the client executes set_state with power None, temp 30, and brightness 15
    Then a 0x0710 SET_LIGHT_STATE frame is sent with payload bytes [0x00, 0x1E, 0x0F]
    And the lamp acknowledges with 0x07AC matching the request sequence number
    And subsequent 0x0711 GET_LIGHT_STATE confirms power remains OFF with temp 30 and brightness 15

  Scenario: Redacting internal pairing token from 0x0701 DeviceInfo payloads
    Given a 67-byte 0x0701 GET_DEVICE_INFO payload containing 6 length-prefixed strings
    When parse_device_info decodes the payload
    Then model, serial, manufacturer, device_id, and colon-formatted mac_address are exposed
    And the 5th string (internal pairing token) is excluded from serialized output and logs

  Scenario: Round-tripping 100-step 16-bit Warm/Cool PWM Gamma LUTs (0x0713 / 0x0714)
    Given a 100-entry table of (warm_u16, cool_u16) PWM duty pairs for table index 1
    When encoded as a 401-byte 0x0713/0x0714 payload and decoded back
    Then all 100 (warm_u16, cool_u16) entries match identically

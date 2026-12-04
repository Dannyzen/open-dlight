Feature: Standalone Pigweed Firmware, Rust pw_kernel Core, and Agentic MCP Control
  As a developer and AI agent operator using a Google dLight (Model GED7 / GLAMP001)
  I want deterministic standalone Pigweed + Rust firmware, Google Home Local SDK parity, and an MCP tool server
  So that agents, voice assistants, and physical touch gestures work together safely without cloud dependencies

  Scenario: 14W constant-power thermal invariant across Warm and Cool LEDC channels
    Given a GED7 dual-channel tunable-white lamp with GPIO 32 (6000K Cool) and GPIO 33 (2600K Warm)
    When any static state or temporal effect computes PWM duty cycles
    Then combined warm_permille + cool_permille never exceeds 1050 permille
    And 10-bit 20 kHz LEDC register values never exceed 1023

  Scenario: Off-safe staging and non-blocking temporal agent waveforms
    Given the lamp is currently powered OFF
    When an agent stages brightness 40% and color temperature 2800K without setting on=true
    Then both warm and cool PWM outputs remain strictly 0
    When an agent triggers a "needs_approval_amber_pulse", "task_complete_cool_chime", or "meeting_warning_5m" waveform
    Then the deterministic tick engine modulates brightness and Kelvin smoothly over integer ticks without blocking RPC or touch input
    And finite-cycle alerts restore the previous steady lamp state upon completion

  Scenario: Physical Tap-to-Approve human-in-the-loop gate
    Given an AI agent invokes dlight_wait_for_touch over HTTP :3380 or USB 0x55AA
    When the user taps the capacitive power pad or swipes brightness up
    Then the lamp plays a 6000K confirmation chime, restores its prior state, and returns decision "approved"
    When the user swipes brightness down to 20% or below
    Then the lamp restores its prior state and returns decision "rejected"

  Scenario: Autonomous BLE + Android Wi-Fi Sit-to-Wake presence
    Given sit-to-wake presence is enabled via POST /api/presence with rssi_threshold_dbm or phone_ip
    When a matching BLE advertisement >= rssi_threshold_dbm or reachable Android LAN TCP SYN/RST is observed while the lamp is OFF
    Then the lamp wakes smoothly via a 3-second Sunrise ramp
    And if the user manually turns the lamp OFF while still at the desk, auto-wake stays suppressed until departure and return

  Scenario: Cable-free wireless OTA and Google Home Local Home SDK bridge
    Given open_dlight_ged7 boots from ota_1 while preserving stock Google v3.0.4 in ota_0
    Then it applies GL_MAC and authenticates GL_DID from read-only factory_nvs (0x340000)
    And responds to _ged7._tcp.local. mDNS (:5353), Nest UDP (:9478 -> :9487), and TCP :3333 EXECUTE/UPDATE commands
    And HTTP POST /api/ota streams verified ESP32 images into the inactive OTA slot with 60s OtaRollbackGuard protection

  Scenario: Zero-secret Model Context Protocol (MCP) stdio tool execution
    Given an AI agent connected to "open-dlight mcp" over JSON-RPC 2.0 stdio
    When the agent calls tools/list and invokes any of the 6 dlight_* tools
    Then the server validates Kelvin (2600..6000) and brightness (0..100) fail-closed
    And tool responses never expose raw pairing tokens (local_device_id / GL_DID) or Wi-Fi credentials

Feature: Standalone Pigweed Firmware, Rust pw_kernel Core, and Agentic MCP Control
  As a developer and AI agent operator using a Google dLight (Model GED7 / GLAMP001)
  I want deterministic standalone Pigweed + Rust firmware and an MCP tool server
  So that agents can safely drive expressive 2600K-6000K tunable-white light cues without cloud dependencies or thermal overdrive

  Scenario: 14W constant-power thermal invariant across Warm and Cool LEDC channels
    Given a GED7 dual-channel tunable-white lamp with GPIO 32 (6000K Cool) and GPIO 33 (2600K Warm)
    When any static state or temporal effect computes PWM duty cycles
    Then combined warm_permille + cool_permille never exceeds 1050 permille
    And 10-bit 20 kHz LEDC register values never exceed 1023

  Scenario: Off-safe staging and non-blocking temporal agent waveforms
    Given the lamp is currently powered OFF
    When an agent stages brightness 40% and color temperature 2800K without setting on=true
    Then both warm and cool PWM outputs remain strictly 0
    When an agent triggers a "needs_approval_amber_pulse" or "task_complete_cool_chime" waveform
    Then the deterministic tick engine modulates brightness and Kelvin smoothly over integer ticks without blocking RPC or touch input
    And finite-cycle alerts restore the previous steady lamp state upon completion

  Scenario: Standalone Megawin 0x55AA UART bridge and HTTP :3380 control parity
    Given open_dlight_ged7 is running standalone on the ESP32 connected to MG84FL54BD via UART1 (TX=GPIO18, RX=GPIO5)
    When the USB host sends 0x0710 SetState, 0x0711 GetState, or 0x0741 QUERY_DEVICE_STATES frames
    Then the standalone coordinator updates the 20 kHz LEDC channels and replies with valid XMODEM-CRC16 0x55AA frames
    And HTTP POST /api/state on port 3380 updates power, brightness, Kelvin, and active waveform atomically

  Scenario: Zero-secret Model Context Protocol (MCP) stdio tool execution
    Given an AI agent connected to "open-dlight mcp" over JSON-RPC 2.0 stdio
    When the agent calls tools/list and invokes dlight_set_light or dlight_signal_agent_event
    Then the server validates Kelvin (2600..6000) and brightness (0..100) fail-closed
    And tool responses never expose raw pairing tokens (local_device_id) or Wi-Fi credentials

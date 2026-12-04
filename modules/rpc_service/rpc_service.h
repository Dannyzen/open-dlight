// Copyright 2026 The open-dlight Authors
// SPDX-License-Identifier: Apache-2.0
//
// Pigweed RPC & standalone 0x55AA UART coordinator bridging host/agent commands,
// physical touch inputs, and Megawin MG84FL54BD USB HID frames.

#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

#include "modules/lighting_engine/lighting_engine.h"
#include "modules/megawin_codec/megawin_codec.h"

namespace open_dlight::rpc {

class MegawinTxSink {
 public:
  virtual ~MegawinTxSink() = default;
  virtual bool SendMegawinFrame(std::span<const uint8_t> frame) noexcept = 0;
};

// Hardware seam for ESP-IDF `esp_ota_ops` dual-slot rollback management.
class BootPartitionControl {
 public:
  virtual ~BootPartitionControl() = default;
  virtual bool RollbackToPreviousSlotAndReboot() noexcept = 0;
  virtual bool MarkCurrentSlotValid() noexcept = 0;
};

class SystemControl {
 public:
  virtual ~SystemControl() = default;
  virtual void RebootDevice() noexcept = 0;
};

class OtaRollbackGuard {
 public:
  OtaRollbackGuard(BootPartitionControl* control,
                   bool pending_verify,
                   uint32_t deadline_ms = 60000U) noexcept
      : control_(control),
        pending_verify_(pending_verify),
        deadline_ms_(deadline_ms) {}

  [[nodiscard]] bool is_pending_verify() const noexcept {
    return pending_verify_;
  }

  bool ConfirmImage() noexcept;
  bool PollElapsed(uint32_t elapsed_ms) noexcept;

 private:
  BootPartitionControl* control_;
  bool pending_verify_;
  uint32_t deadline_ms_;
};

class DLightCoordinator {
 public:
  explicit DLightCoordinator(MegawinTxSink* tx_sink,
                             SystemControl* sys_control = nullptr) noexcept
      : tx_sink_(tx_sink), sys_control_(sys_control) {}

  [[nodiscard]] const lighting::ComputedState& state() const noexcept {
    return engine_.state();
  }

  const lighting::ComputedState& SetStateFromHost(
      const lighting::StatePatch& patch) noexcept;

  const lighting::ComputedState& StartWaveformFromHost(
      lighting::WaveformKind kind,
      uint16_t target_kelvin,
      uint8_t peak_brightness_pct,
      uint32_t period_ms,
      uint16_t cycles) noexcept;

  const lighting::ComputedState& Tick(uint32_t dt_ms) noexcept;

  // Updates state from on-board capacitive touch (WTC401 / TK18) and pushes a
  // spontaneous 0x0712 touch telemetry frame over UART1 -> USB HID.
  const lighting::ComputedState& NotifyLocalTouchState(
      bool on,
      uint8_t slider_0_100,
      uint8_t brightness_pct) noexcept;

  // Feeds raw bytes from the Megawin UART1 link (GPIO 5 RX -> GPIO 18 TX);
  // handles standalone 0x0700 Ping, 0x0701 GetInfo, 0x0710 SetState, 0x0711
  // GetState, 0x0712 EventState, 0x0714 GetPwmLut, 0x0741 JSON queries, and
  // 0x0752 Reboot.
  bool OnMegawinRxBytes(std::span<const uint8_t> rx_bytes) noexcept;

  void SetMacHex12(const char* mac_hex12) noexcept;

 private:
  void EmitFrame(uint16_t opcode,
                 std::span<const uint8_t> payload,
                 uint8_t seq) noexcept;
  void HandleFrame(const megawin::FrameView& frame,
                   bool& state_updated) noexcept;

  MegawinTxSink* tx_sink_;
  SystemControl* sys_control_;
  lighting::LightingEngine engine_{};
  megawin::StreamDecoder decoder_{};
  uint8_t next_seq_ = 1;
  char mac_hex12_[13] = "000000000000";
};

struct GoogleHomeIdentity {
  char device_id[24] = "";       // `GL_DID` from `factory_nvs` `google_cfg`
  char mac_hex12[13] = "000000000000";  // `GL_MAC` uppercase 12-hex
  char hw_version[8] = "1.2";
  char sw_version[16] = "3.0.4";
  uint8_t ipv4[4] = {0, 0, 0, 0};
};

// Validates the 40-byte Nest Speaker UDP :9478 discovery probe
// ("476f6f676c654e50455f457269635f5761796e65") and writes the exact unframed
// JSON reply sent to <sender_ip>:9487. Returns 0 if `probe` does not match.
[[nodiscard]] size_t HandleGoogleHomeUdpProbe(
    std::span<const uint8_t> probe,
    const GoogleHomeIdentity& id,
    std::span<uint8_t> out_json) noexcept;

// Processes a raw UTF-8 JSON request on TCP :3333 (`QUERY_DEVICE_INFO`,
// `QUERY_DEVICE_STATES`, `EXECUTE`), validating `deviceId == id.device_id`
// fail-closed and writing the 4-byte big-endian length-prefixed JSON reply.
[[nodiscard]] size_t HandleGoogleHomeTcpRequest(
    std::span<const uint8_t> req_json,
    const GoogleHomeIdentity& id,
    DLightCoordinator& coordinator,
    std::span<uint8_t> out_framed,
    bool& out_state_changed) noexcept;

// Builds an RFC 6762 mDNS response packet advertising:
//   - PTR `_ged7._tcp.local.` -> `GLAMP_<device_id>._ged7._tcp.local.`
//   - SRV `GLAMP_<device_id>._ged7._tcp.local.` -> port 80 `GLAMP_<device_id>.local.`
//   - TXT `HW=...`, `MAC=...`, `FW=...`, `Model=GLAMP001`
//   - A   `GLAMP_<device_id>.local.` -> `id.ipv4`
[[nodiscard]] size_t BuildGed7MdnsResponse(
    const GoogleHomeIdentity& id,
    std::span<uint8_t> out_pkt) noexcept;

[[nodiscard]] bool IsGed7MdnsQuery(std::span<const uint8_t> pkt,
                                   const GoogleHomeIdentity& id) noexcept;

}  // namespace open_dlight::rpc

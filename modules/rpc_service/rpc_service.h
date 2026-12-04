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

}  // namespace open_dlight::rpc

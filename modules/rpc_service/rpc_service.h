// Copyright 2026 The open-dlight Authors
// SPDX-License-Identifier: Apache-2.0
//
// Pigweed pw_rpc service implementation bridging dlight.v1 RPCs to the
// LightingEngine and Megawin 0x55AA co-processor link.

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

// Self-reverting deadman timer for screwdriver-free Dual-OTA (`ota_1`) updates:
// Even if the factory 2021 bootloader was compiled without automatic app
// rollback, `OtaRollbackGuard` reverts `otadata` back to stock `ota_0` and
// restarts if no host RPC confirms health within `deadline_ms` (default 60s).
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
  explicit DLightCoordinator(MegawinTxSink* tx_sink) noexcept
      : tx_sink_(tx_sink) {}

  [[nodiscard]] const lighting::ComputedState& state() const noexcept {
    return engine_.state();
  }

  // Applies an RPC patch and forwards the atomic [power, slider, brightness]
  // 0x0710 frame to the Megawin co-processor so touch-bar LEDs/state stay in
  // lockstep without unintended power-on side effects.
  const lighting::ComputedState& SetStateFromHost(
      const lighting::StatePatch& patch) noexcept;

  // Feeds raw bytes from the internal Megawin UART/SPI bus; returns true when
  // a valid 0x0712 touch telemetry packet updated the coordinator state.
  bool OnMegawinRxBytes(std::span<const uint8_t> rx_bytes) noexcept;

 private:
  MegawinTxSink* tx_sink_;
  lighting::LightingEngine engine_{};
  megawin::StreamDecoder decoder_{};
  uint8_t next_seq_ = 1;
};

}  // namespace open_dlight::rpc

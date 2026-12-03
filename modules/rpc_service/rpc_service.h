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

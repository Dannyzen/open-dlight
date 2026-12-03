// Copyright 2026 The open-dlight Authors
// SPDX-License-Identifier: Apache-2.0

#include "modules/rpc_service/rpc_service.h"

#include <array>

namespace open_dlight::rpc {

const lighting::ComputedState& DLightCoordinator::SetStateFromHost(
    const lighting::StatePatch& patch) noexcept {
  const auto& updated = engine_.ApplyPatch(patch);
  if (tx_sink_ != nullptr) {
    const std::array<uint8_t, 3> payload = {
        static_cast<uint8_t>(updated.on ? 1U : 0U),
        updated.slider_0_100,
        updated.brightness_pct,
    };
    std::array<uint8_t, 16> frame_buf{};
    const size_t n = megawin::EncodeFrame(megawin::kOpcodeSetState, payload,
                                          next_seq_++, frame_buf);
    if (n > 0U) {
      (void)tx_sink_->SendMegawinFrame(
          std::span<const uint8_t>(frame_buf.data(), n));
    }
  }
  return updated;
}

bool DLightCoordinator::OnMegawinRxBytes(
    std::span<const uint8_t> rx_bytes) noexcept {
  bool state_updated = false;
  megawin::FrameView frame{};
  for (const uint8_t byte : rx_bytes) {
    if (decoder_.PushByte(byte, frame) && frame.crc_valid &&
        (frame.opcode == megawin::kOpcodeEventState ||
         frame.opcode == megawin::kOpcodeGetState) &&
        frame.payload_len == 3U) {
      (void)engine_.ApplyMegawinTelemetry(frame.payload[0] != 0U,
                                          frame.payload[1], frame.payload[2]);
      state_updated = true;
    }
  }
  return state_updated;
}

bool OtaRollbackGuard::ConfirmImage() noexcept {
  if (!pending_verify_) {
    return true;
  }
  if (control_ != nullptr && control_->MarkCurrentSlotValid()) {
    pending_verify_ = false;
    return true;
  }
  return false;
}

bool OtaRollbackGuard::PollElapsed(uint32_t elapsed_ms) noexcept {
  if (!pending_verify_ || elapsed_ms < deadline_ms_) {
    return false;
  }
  pending_verify_ = false;
  if (control_ != nullptr) {
    return control_->RollbackToPreviousSlotAndReboot();
  }
  return false;
}

}  // namespace open_dlight::rpc

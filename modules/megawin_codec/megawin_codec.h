// Copyright 2026 The open-dlight Authors
// SPDX-License-Identifier: Apache-2.0
//
// Zero-heap C++20 codec for the Google dLight 0x55AA Megawin co-processor link.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace open_dlight::megawin {

inline constexpr uint8_t kSyncByte0 = 0x55;
inline constexpr uint8_t kSyncByte1 = 0xAA;

inline constexpr uint16_t kOpcodePing = 0x0700;
inline constexpr uint16_t kOpcodeGetInfo = 0x0701;
inline constexpr uint16_t kOpcodeSetState = 0x0710;
inline constexpr uint16_t kOpcodeGetState = 0x0711;
inline constexpr uint16_t kOpcodeEventState = 0x0712;
inline constexpr uint16_t kOpcodeSetPwmLut = 0x0713;
inline constexpr uint16_t kOpcodeGetPwmLut = 0x0714;
inline constexpr uint16_t kOpcodeCommitPwmLut = 0x0715;
inline constexpr uint16_t kOpcodeGetTouchConfig = 0x0730;
inline constexpr uint16_t kOpcodeSendEsp32Json = 0x0741;
inline constexpr uint16_t kOpcodeEsp32JsonOrLog = 0x0742;
inline constexpr uint16_t kOpcodeStartTelemetry = 0x0750;
inline constexpr uint16_t kOpcodeEventTelemetry = 0x0751;
inline constexpr uint16_t kOpcodeRebootEsp32 = 0x0752;
inline constexpr uint16_t kOpcodeAck = 0x07AC;

// Megawin MG84FL54BD EasyPOD_UART v1.04 hooks HID Feature Report 0x40 to jump
// into its 2 KB USB DFU ISP bootloader (0x0E6A:0x030B). Never transmit 0x40!
inline constexpr uint8_t kHidFeatureReportDfuId = 0x40;

inline constexpr size_t kMinTailLen = 5;
inline constexpr size_t kMaxTailLen = 1024;
inline constexpr size_t kMaxFrameSize = 4 + kMaxTailLen;

[[nodiscard]] constexpr uint16_t Crc16Xmodem(
    std::span<const uint8_t> data) noexcept {
  uint32_t crc = 0x0000U;
  for (const uint8_t byte : data) {
    crc ^= (static_cast<uint32_t>(byte) << 8U);
    for (int bit = 0; bit < 8; ++bit) {
      if ((crc & 0x8000U) != 0U) {
        crc = ((crc << 1U) ^ 0x1021U) & 0xFFFFU;
      } else {
        crc = (crc << 1U) & 0xFFFFU;
      }
    }
  }
  return static_cast<uint16_t>(crc);
}

[[nodiscard]] size_t EncodeFrame(uint16_t opcode,
                                 std::span<const uint8_t> payload,
                                 uint8_t seq,
                                 std::span<uint8_t> out) noexcept;

// Encodes a 2-byte big-endian length prefix followed by `body` for 0x0741/0x0742
// USB-to-ESP32 JSON/log tunnel frames. Returns 0 if `out` is too small.
[[nodiscard]] size_t EncodeLengthPrefixedPayload(
    std::span<const uint8_t> body,
    std::span<uint8_t> out) noexcept;

// Decodes a 0x0741/0x0742 payload (`uint16_be_len + body`). Fails closed
// (returns false) if truncated.
[[nodiscard]] bool DecodeLengthPrefixedPayload(
    std::span<const uint8_t> payload,
    std::span<const uint8_t>& out_body) noexcept;

struct FrameView {
  uint16_t opcode = 0;
  const uint8_t* payload = nullptr;
  size_t payload_len = 0;
  uint8_t seq = 0;
  uint16_t crc_received = 0;
  uint16_t crc_computed = 0;
  bool crc_valid = false;
};

class StreamDecoder {
 public:
  StreamDecoder() = default;

  // Feeds one byte; returns true and populates `out_frame` when a full frame
  // has been reassembled. Returned `out_frame.payload` stays valid until the
  // next `PushByte` call.
  [[nodiscard]] bool PushByte(uint8_t byte, FrameView& out_frame) noexcept;

  [[nodiscard]] size_t discarded_bytes() const noexcept {
    return discarded_bytes_;
  }

 private:
  void ShiftBuffer(size_t count) noexcept;

  std::array<uint8_t, kMaxFrameSize> buf_{};
  size_t len_ = 0;
  size_t discarded_bytes_ = 0;
  std::array<uint8_t, kMaxFrameSize> emitted_{};
};

}  // namespace open_dlight::megawin

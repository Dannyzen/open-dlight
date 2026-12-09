// Copyright 2026 The open-dlight Authors
// SPDX-License-Identifier: Apache-2.0

#include "modules/megawin_codec/megawin_codec.h"

#include <algorithm>
#include <cstring>

namespace open_dlight::megawin {

size_t EncodeFrame(uint16_t opcode,
                   std::span<const uint8_t> payload,
                   uint8_t seq,
                   std::span<uint8_t> out) noexcept {
  if (payload.size() > (kMaxTailLen - kMinTailLen)) {
    return 0U;
  }
  const size_t tail_len = 2U + payload.size() + 1U + 2U;
  const size_t total_len = 4U + tail_len;
  if (out.size() < total_len) {
    return 0U;
  }

  out[0] = kSyncByte0;
  out[1] = kSyncByte1;
  out[2] = static_cast<uint8_t>((tail_len >> 8U) & 0xFFU);
  out[3] = static_cast<uint8_t>(tail_len & 0xFFU);
  out[4] = static_cast<uint8_t>((opcode >> 8U) & 0xFFU);
  out[5] = static_cast<uint8_t>(opcode & 0xFFU);
  if (!payload.empty()) {
    std::copy(payload.begin(), payload.end(), out.begin() + 6);
  }
  const size_t seq_offset = 6U + payload.size();
  out[seq_offset] = seq;

  const uint16_t crc = Crc16Xmodem(out.subspan(0U, seq_offset + 1U));
  out[seq_offset + 1U] = static_cast<uint8_t>((crc >> 8U) & 0xFFU);
  out[seq_offset + 2U] = static_cast<uint8_t>(crc & 0xFFU);
  return total_len;
}

size_t EncodeLengthPrefixedPayload(std::span<const uint8_t> body,
                                   std::span<uint8_t> out) noexcept {
  const size_t total = 2U + body.size();
  if (body.size() > 0xFFFFU || out.size() < total) {
    return 0U;
  }
  out[0] = static_cast<uint8_t>((body.size() >> 8U) & 0xFFU);
  out[1] = static_cast<uint8_t>(body.size() & 0xFFU);
  if (!body.empty()) {
    std::copy(body.begin(), body.end(), out.begin() + 2);
  }
  return total;
}

bool DecodeLengthPrefixedPayload(std::span<const uint8_t> payload,
                                 std::span<const uint8_t>& out_body) noexcept {
  if (payload.size() < 2U) {
    return false;
  }
  const size_t declared =
      (static_cast<size_t>(payload[0]) << 8U) | static_cast<size_t>(payload[1]);
  if (payload.size() < 2U + declared) {
    return false;
  }
  out_body = payload.subspan(2U, declared);
  return true;
}

void StreamDecoder::ShiftBuffer(size_t count) noexcept {
  if (count >= len_) {
    len_ = 0U;
    return;
  }
  std::memmove(buf_.data(), buf_.data() + count, len_ - count);
  len_ -= count;
}

bool StreamDecoder::PushByte(uint8_t byte, FrameView& out_frame) noexcept {
  if (len_ == buf_.size()) {
    ShiftBuffer(1U);
    ++discarded_bytes_;
  }
  buf_[len_++] = byte;

  while (len_ >= 2U) {
    if (buf_[0] != kSyncByte0) {
      ShiftBuffer(1U);
      ++discarded_bytes_;
      continue;
    }
    if (buf_[1] != kSyncByte1) {
      ShiftBuffer(1U);
      ++discarded_bytes_;
      continue;
    }
    if (len_ < 4U) {
      return false;
    }
    const size_t tail_len =
        (static_cast<size_t>(buf_[2]) << 8U) | static_cast<size_t>(buf_[3]);
    if (tail_len < kMinTailLen || tail_len > kMaxTailLen) {
      ShiftBuffer(2U);
      discarded_bytes_ += 2U;
      continue;
    }
    const size_t total_len = 4U + tail_len;
    if (len_ < total_len) {
      return false;
    }

    std::memcpy(emitted_.data(), buf_.data(), total_len);
    ShiftBuffer(total_len);

    const uint16_t opcode = static_cast<uint16_t>(
        (static_cast<uint32_t>(emitted_[4]) << 8U) |
        static_cast<uint32_t>(emitted_[5]));
    const size_t payload_len = tail_len - 5U;
    const uint8_t seq = emitted_[6U + payload_len];
    const uint16_t crc_rx = static_cast<uint16_t>(
        (static_cast<uint32_t>(emitted_[7U + payload_len]) << 8U) |
        static_cast<uint32_t>(emitted_[8U + payload_len]));
    const uint16_t crc_calc =
        Crc16Xmodem(std::span<const uint8_t>(emitted_.data(), total_len - 2U));

    out_frame.opcode = opcode;
    out_frame.payload = emitted_.data() + 6U;
    out_frame.payload_len = payload_len;
    out_frame.seq = seq;
    out_frame.crc_received = crc_rx;
    out_frame.crc_computed = crc_calc;
    out_frame.crc_valid = (crc_rx == crc_calc);
    return true;
  }

  return false;
}

}  // namespace open_dlight::megawin

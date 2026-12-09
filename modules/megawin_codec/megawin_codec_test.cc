// Copyright 2026 The open-dlight Authors
// SPDX-License-Identifier: Apache-2.0

#include "modules/megawin_codec/megawin_codec.h"

#include <array>
#include <cstddef>
#include <cstdint>

#include "modules/test_support/unit_test.h"

namespace open_dlight::megawin {
namespace {

TEST(MegawinCodecTest, Crc16MatchesHardwareCapturedFrames) {
  // Captured live from Google dLight (GLAMP001): 55 aa 00 08 07 12 01 46 0d 43 1f 5d
  constexpr std::array<uint8_t, 10> kFrameBody = {
      0x55, 0xAA, 0x00, 0x08, 0x07, 0x12, 0x01, 0x46, 0x0D, 0x43};
  EXPECT_EQ(Crc16Xmodem(kFrameBody), static_cast<uint16_t>(0x1F5D));
}

TEST(MegawinCodecTest, EncodeFrameProducesExactHardwareBytes) {
  std::array<uint8_t, 32> out{};
  constexpr std::array<uint8_t, 3> kPayload = {0x01, 0x46, 0x0D};
  const size_t written = EncodeFrame(kOpcodeEventState, kPayload, 0x43, out);
  EXPECT_EQ(written, static_cast<size_t>(12));
  EXPECT_EQ(out[0], static_cast<uint8_t>(0x55));
  EXPECT_EQ(out[1], static_cast<uint8_t>(0xAA));
  EXPECT_EQ(out[10], static_cast<uint8_t>(0x1F));
  EXPECT_EQ(out[11], static_cast<uint8_t>(0x5D));

  // Buffer too small fails closed with 0 bytes written.
  std::array<uint8_t, 8> tiny{};
  EXPECT_EQ(EncodeFrame(kOpcodeEventState, kPayload, 0x43, tiny),
            static_cast<size_t>(0));
}

TEST(MegawinCodecTest, StreamDecoderReassemblesFragmentedChunksAndResyncs) {
  StreamDecoder decoder;
  FrameView decoded{};

  // Leading garbage + false 0x55AA with invalid tail_len (0x0001) + valid frame
  constexpr std::array<uint8_t, 6> kGarbageAndFalseHeader = {
      0x99, 0x55, 0x00, 0x55, 0xAA, 0x00};
  for (uint8_t b : kGarbageAndFalseHeader) {
    EXPECT_FALSE(decoder.PushByte(b, decoded));
  }
  EXPECT_FALSE(decoder.PushByte(0x01, decoded));

  // Feed fragmented valid frame: 55 aa 00 08 07 12 00 46 0d 44 19 0e
  constexpr std::array<uint8_t, 12> kValidFrame = {
      0x55, 0xAA, 0x00, 0x08, 0x07, 0x12, 0x00, 0x46, 0x0D, 0x44, 0x19, 0x0E};
  for (size_t i = 0; i < kValidFrame.size() - 1; ++i) {
    EXPECT_FALSE(decoder.PushByte(kValidFrame[i], decoded));
  }
  EXPECT_TRUE(decoder.PushByte(kValidFrame.back(), decoded));
  EXPECT_TRUE(decoded.crc_valid);
  EXPECT_EQ(decoded.opcode, kOpcodeEventState);
  EXPECT_EQ(decoded.payload_len, static_cast<size_t>(3));
  EXPECT_EQ(decoded.payload[0], static_cast<uint8_t>(0x00));
  EXPECT_EQ(decoded.payload[1], static_cast<uint8_t>(0x46));
  EXPECT_EQ(decoded.payload[2], static_cast<uint8_t>(0x0D));
  EXPECT_EQ(decoded.seq, static_cast<uint8_t>(0x44));
  EXPECT_EQ(decoder.discarded_bytes(), static_cast<size_t>(7));
}

TEST(MegawinCodecTest, StreamDecoderFlagsCorruptedCrc) {
  StreamDecoder decoder;
  FrameView decoded{};
  constexpr std::array<uint8_t, 12> kBadCrcFrame = {
      0x55, 0xAA, 0x00, 0x08, 0x07, 0x12, 0x01, 0x46, 0x22, 0x49, 0xFF, 0xFF};
  for (size_t i = 0; i < kBadCrcFrame.size() - 1; ++i) {
    EXPECT_FALSE(decoder.PushByte(kBadCrcFrame[i], decoded));
  }
  EXPECT_TRUE(decoder.PushByte(kBadCrcFrame.back(), decoded));
  EXPECT_FALSE(decoded.crc_valid);
}

TEST(MegawinCodecTest, LengthPrefixedEsp32TunnelPayloadsRoundTripAndFailClosed) {
  EXPECT_EQ(kOpcodeCommitPwmLut, static_cast<uint16_t>(0x0715));
  EXPECT_EQ(kOpcodeGetTouchConfig, static_cast<uint16_t>(0x0730));
  EXPECT_EQ(kOpcodeSendEsp32Json, static_cast<uint16_t>(0x0741));
  EXPECT_EQ(kOpcodeEsp32JsonOrLog, static_cast<uint16_t>(0x0742));
  EXPECT_EQ(kOpcodeStartTelemetry, static_cast<uint16_t>(0x0750));
  EXPECT_EQ(kOpcodeEventTelemetry, static_cast<uint16_t>(0x0751));
  EXPECT_EQ(kOpcodeRebootEsp32, static_cast<uint16_t>(0x0752));
  EXPECT_EQ(kHidFeatureReportDfuId, static_cast<uint8_t>(0x40));

  constexpr std::array<uint8_t, 4> kJson = {'{', '"', 'a', '}'};
  std::array<uint8_t, 8> encoded{};
  const size_t n = EncodeLengthPrefixedPayload(kJson, encoded);
  EXPECT_EQ(n, static_cast<size_t>(6));
  EXPECT_EQ(encoded[0], static_cast<uint8_t>(0x00));
  EXPECT_EQ(encoded[1], static_cast<uint8_t>(0x04));

  std::span<const uint8_t> body{};
  EXPECT_TRUE(DecodeLengthPrefixedPayload(
      std::span<const uint8_t>(encoded.data(), n), body));
  EXPECT_EQ(body.size(), static_cast<size_t>(4));
  EXPECT_EQ(body[0], static_cast<uint8_t>('{'));

  // Too-small output buffer and truncated input buffer fail closed.
  std::array<uint8_t, 3> tiny{};
  EXPECT_EQ(EncodeLengthPrefixedPayload(kJson, tiny), static_cast<size_t>(0));
  EXPECT_FALSE(DecodeLengthPrefixedPayload(
      std::span<const uint8_t>(encoded.data(), 3), body));

  // Verify 1024-byte tail parity with Python/TypeScript codecs (600-byte payload).
  std::array<uint8_t, 600> large_pl{};
  large_pl.fill(0x41U);
  std::array<uint8_t, 1040> large_out{};
  const size_t large_n = EncodeFrame(kOpcodeSendEsp32Json, large_pl, 0x77, large_out);
  EXPECT_EQ(large_n, static_cast<size_t>(609));
  if (large_n > 0U) {
    StreamDecoder dec;
    FrameView fv{};
    for (size_t i = 0; i < large_n - 1U; ++i) {
      EXPECT_FALSE(dec.PushByte(large_out[i], fv));
    }
    EXPECT_TRUE(dec.PushByte(large_out[large_n - 1U], fv));
    EXPECT_TRUE(fv.crc_valid);
    EXPECT_EQ(fv.payload_len, static_cast<size_t>(600));
  }
  std::array<uint8_t, 1020> over_pl{};
  std::array<uint8_t, 1040> over_out{};
  EXPECT_EQ(EncodeFrame(kOpcodeSendEsp32Json, over_pl, 0x78, over_out),
            static_cast<size_t>(0));
}

}  // namespace
}  // namespace open_dlight::megawin

#ifdef OPEN_DLIGHT_STANDALONE_TEST
int main() {
  for (const auto& tc : ::open_dlight::test_detail::Registry()) {
    tc.fn();
  }
  if (::open_dlight::test_detail::Failures() > 0) {
    std::fprintf(stderr, "FAILED: %d assertion(s)\n",
                 ::open_dlight::test_detail::Failures());
    return 1;
  }
  std::printf("PASSED %zu C++20 MegawinCodec tests\n",
              ::open_dlight::test_detail::Registry().size());
  return 0;
}
#endif

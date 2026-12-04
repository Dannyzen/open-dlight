// Copyright 2026 The open-dlight Authors
// SPDX-License-Identifier: Apache-2.0

#include "modules/rpc_service/rpc_service.h"

#include <array>
#include <vector>

#include "modules/test_support/unit_test.h"

namespace open_dlight::rpc {
namespace {

class CaptureSink final : public MegawinTxSink {
 public:
  bool SendMegawinFrame(std::span<const uint8_t> frame) noexcept override {
    sent.assign(frame.begin(), frame.end());
    return true;
  }
  std::vector<uint8_t> sent;
};

TEST(RpcServiceTest, HostSetStateEmitsAtomicMegawinSetFrame) {
  CaptureSink sink;
  DLightCoordinator coord(&sink);

  lighting::StatePatch patch{};
  patch.has_on = false;  // Keep off!
  patch.has_brightness = true;
  patch.brightness_pct = 40;
  patch.has_kelvin = true;
  patch.color_temp_kelvin = 3000;

  const auto& st = coord.SetStateFromHost(patch);
  EXPECT_FALSE(st.on);
  EXPECT_EQ(st.brightness_pct, static_cast<uint8_t>(40));
  EXPECT_EQ(sink.sent.size(), static_cast<size_t>(12));
  EXPECT_EQ(sink.sent[4], static_cast<uint8_t>(0x07));
  EXPECT_EQ(sink.sent[5], static_cast<uint8_t>(0x10));
  EXPECT_EQ(sink.sent[6], static_cast<uint8_t>(0x00));  // Still OFF
  EXPECT_EQ(sink.sent[8], static_cast<uint8_t>(40));
}

TEST(RpcServiceTest, MegawinTouchPacketUpdatesCoordinatorState) {
  CaptureSink sink;
  DLightCoordinator coord(&sink);

  // Valid hardware touch frame: 55 aa 00 08 07 12 01 46 22 49 a8 cf
  constexpr std::array<uint8_t, 12> kTouch = {
      0x55, 0xAA, 0x00, 0x08, 0x07, 0x12, 0x01, 0x46, 0x22, 0x49, 0xA8, 0xCF};
  EXPECT_TRUE(coord.OnMegawinRxBytes(kTouch));
  EXPECT_TRUE(coord.state().on);
  EXPECT_EQ(coord.state().slider_0_100, static_cast<uint8_t>(0x46));
  EXPECT_EQ(coord.state().brightness_pct, static_cast<uint8_t>(0x22));
}

class FakeBootControl final : public BootPartitionControl {
 public:
  bool RollbackToPreviousSlotAndReboot() noexcept override {
    ++rollback_calls;
    return true;
  }
  bool MarkCurrentSlotValid() noexcept override {
    ++confirm_calls;
    return true;
  }
  int rollback_calls = 0;
  int confirm_calls = 0;
};

TEST(RpcServiceTest, OtaRollbackGuardRevertsUnconfirmedBootAndDisarmsOnConfirm) {
  FakeBootControl boot;
  OtaRollbackGuard guard(&boot, /*pending_verify=*/true, /*deadline_ms=*/60000U);

  EXPECT_FALSE(guard.PollElapsed(/*elapsed_ms=*/59999U));
  EXPECT_EQ(boot.rollback_calls, 0);

  // Reaching 60000 ms without confirmation triggers automatic rollback to ota_0!
  EXPECT_TRUE(guard.PollElapsed(/*elapsed_ms=*/60000U));
  EXPECT_EQ(boot.rollback_calls, 1);

  // Second instance confirmed via RPC before deadline never rolls back.
  FakeBootControl boot2;
  OtaRollbackGuard confirmed(&boot2, /*pending_verify=*/true, /*deadline_ms=*/60000U);
  EXPECT_TRUE(confirmed.ConfirmImage());
  EXPECT_EQ(boot2.confirm_calls, 1);
  EXPECT_FALSE(confirmed.PollElapsed(/*elapsed_ms=*/90000U));
  EXPECT_EQ(boot2.rollback_calls, 0);
}

TEST(RpcServiceTest, StandaloneUartResponderHandlesSetGetPingJsonAndReboot) {
  class FakeSys final : public SystemControl {
   public:
    void RebootDevice() noexcept override { ++reboots; }
    int reboots = 0;
  } sys;

  CaptureSink sink;
  DLightCoordinator coord(&sink, &sys);
  coord.SetMacHex12("083AF2AABBCC");

  // 0. Host sends 0x0701 GetInfo (0-byte) -> standalone ESP32 replies 0x0701 with 6 strings
  std::array<uint8_t, 16> req{};
  size_t n = megawin::EncodeFrame(megawin::kOpcodeGetInfo, {}, 0x10, req);
  (void)coord.OnMegawinRxBytes(std::span<const uint8_t>(req.data(), n));
  EXPECT_EQ(sink.sent[4], static_cast<uint8_t>(0x07));
  EXPECT_EQ(sink.sent[5], static_cast<uint8_t>(0x01));

  // 1. Host sends 0x0700 Ping (seq=0x11) -> standalone ESP32 replies 0x07AC Ack (seq=0x11)
  n = megawin::EncodeFrame(megawin::kOpcodePing, {}, 0x11, req);
  (void)coord.OnMegawinRxBytes(std::span<const uint8_t>(req.data(), n));
  EXPECT_EQ(sink.sent.size(), static_cast<size_t>(9));
  EXPECT_EQ(sink.sent[4], static_cast<uint8_t>(0x07));
  EXPECT_EQ(sink.sent[5], static_cast<uint8_t>(0xAC));
  EXPECT_EQ(sink.sent[6], static_cast<uint8_t>(0x11));

  // 2. Host sends 0x0710 SetState [1, 50, 80] (seq=0x22) -> updates state & replies 0x07AC Ack
  const std::array<uint8_t, 3> set_pl = {1U, 50U, 80U};
  n = megawin::EncodeFrame(megawin::kOpcodeSetState, set_pl, 0x22, req);
  EXPECT_TRUE(coord.OnMegawinRxBytes(std::span<const uint8_t>(req.data(), n)));
  EXPECT_TRUE(coord.state().on);
  EXPECT_EQ(coord.state().brightness_pct, static_cast<uint8_t>(80));
  EXPECT_EQ(sink.sent[4], static_cast<uint8_t>(0x07));
  EXPECT_EQ(sink.sent[5], static_cast<uint8_t>(0xAC));
  EXPECT_EQ(sink.sent[6], static_cast<uint8_t>(0x22));

  // 3. Local capacitive touch pushes spontaneous 0x0712 EventState over UART1
  (void)coord.NotifyLocalTouchState(true, 100U, 25U);
  EXPECT_EQ(sink.sent[4], static_cast<uint8_t>(0x07));
  EXPECT_EQ(sink.sent[5], static_cast<uint8_t>(0x12));
  EXPECT_EQ(coord.state().color_temp_kelvin, static_cast<uint16_t>(2600));

  // 4. Host sends 0x0711 GetState (0-byte), 0x0714 GetPwmLut, and 0x0741 JSON query
  std::array<uint8_t, 64> big_req{};
  n = megawin::EncodeFrame(megawin::kOpcodeGetState, {}, 0x29, big_req);
  (void)coord.OnMegawinRxBytes(std::span<const uint8_t>(big_req.data(), n));
  EXPECT_EQ(sink.sent[5], static_cast<uint8_t>(0x11));

  const std::array<uint8_t, 1> lut_req = {0U};
  n = megawin::EncodeFrame(megawin::kOpcodeGetPwmLut, lut_req, 0x2A, big_req);
  (void)coord.OnMegawinRxBytes(std::span<const uint8_t>(big_req.data(), n));
  EXPECT_EQ(sink.sent.size(), static_cast<size_t>(410));

  constexpr const char* kJsonStates =
      "{\"commandId\":42,\"type\":\"QUERY_DEVICE_STATES\"}";
  std::array<uint8_t, 64> jpref{};
  const size_t jlen = megawin::EncodeLengthPrefixedPayload(
      std::span<const uint8_t>(
          reinterpret_cast<const uint8_t*>(kJsonStates),
          std::strlen(kJsonStates)),
      jpref);
  std::array<uint8_t, 96> jframe{};
  n = megawin::EncodeFrame(
      megawin::kOpcodeSendEsp32Json,
      std::span<const uint8_t>(jpref.data(), jlen),
      0x2B,
      jframe);
  (void)coord.OnMegawinRxBytes(std::span<const uint8_t>(jframe.data(), n));
  EXPECT_EQ(sink.sent[4], static_cast<uint8_t>(0x07));
  EXPECT_EQ(sink.sent[5], static_cast<uint8_t>(0x42));

  // Host waveform tick coordination
  (void)coord.StartWaveformFromHost(
      lighting::WaveformKind::kDoublePulse, 6000, 90, 500, 1);
  EXPECT_EQ(coord.Tick(500).active_waveform, lighting::WaveformKind::kNone);

  // 5. Host sends 0x0752 Reboot -> replies 0x07AC and triggers SystemControl::RebootDevice()
  n = megawin::EncodeFrame(megawin::kOpcodeRebootEsp32, {}, 0x33, req);
  (void)coord.OnMegawinRxBytes(std::span<const uint8_t>(req.data(), n));
  EXPECT_EQ(sys.reboots, 1);
}

}  // namespace
}  // namespace open_dlight::rpc

#ifdef OPEN_DLIGHT_STANDALONE_TEST
int main() {
  for (const auto& tc : ::open_dlight::test_detail::Registry()) {
    tc.fn();
  }
  if (::open_dlight::test_detail::Failures() > 0) {
    return 1;
  }
  std::printf("PASSED %zu C++20 RpcService tests\n",
              ::open_dlight::test_detail::Registry().size());
  return 0;
}
#endif

// Copyright 2026 The open-dlight Authors
// SPDX-License-Identifier: Apache-2.0

#include "modules/rpc_service/rpc_service.h"

#include <array>
#include <cstring>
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

TEST(RpcServiceTest, GoogleHomeLocalSdkUdpTcpAndMdnsBridge) {
  CaptureSink sink;
  DLightCoordinator coord(&sink);
  GoogleHomeIdentity id{};
  std::snprintf(id.device_id, sizeof(id.device_id), "FAKEDID1");
  std::snprintf(id.mac_hex12, sizeof(id.mac_hex12), "50D213AABBCC");
  id.ipv4[0] = 192;
  id.ipv4[1] = 168;
  id.ipv4[2] = 4;
  id.ipv4[3] = 48;

  // 1. UDP :9478 probe must reject garbage and answer valid 40B probe with unframed JSON
  std::array<uint8_t, 160> udp_out{};
  constexpr const char* kBadProbe = "hello";
  EXPECT_EQ(HandleGoogleHomeUdpProbe(
                std::span<const uint8_t>(
                    reinterpret_cast<const uint8_t*>(kBadProbe), 5),
                id,
                udp_out),
            static_cast<size_t>(0));

  constexpr const char* kProbe = "476f6f676c654e50455f457269635f5761796e65";
  const size_t udp_n = HandleGoogleHomeUdpProbe(
      std::span<const uint8_t>(
          reinterpret_cast<const uint8_t*>(kProbe), std::strlen(kProbe)),
      id,
      udp_out);
  EXPECT_TRUE(udp_n > 60U);
  EXPECT_EQ(udp_out[0], static_cast<uint8_t>('{'));

  // 2. TCP :3333 must reject wrong deviceId and execute valid EXECUTE + QUERY_DEVICE_STATES
  std::array<uint8_t, 384> tcp_out{};
  bool changed = false;
  constexpr const char* kWrongAuth =
      "{\"commandId\":\"c1\",\"deviceId\":\"WRONG\",\"commandType\":\"QUERY_DEVICE_INFO\"}";
  EXPECT_EQ(HandleGoogleHomeTcpRequest(
                std::span<const uint8_t>(
                    reinterpret_cast<const uint8_t*>(kWrongAuth),
                    std::strlen(kWrongAuth)),
                id,
                coord,
                tcp_out,
                changed),
            static_cast<size_t>(0));

  constexpr const char* kExec =
      "{\"commandId\":\"1700_abc\",\"deviceId\":\"FAKEDID1\",\"commandType\":\"EXECUTE\","
      "\"commands\":[{\"on\":true},{\"brightness\":72},{\"color\":{\"temperature\":3100}}]}";
  const size_t exec_n = HandleGoogleHomeTcpRequest(
      std::span<const uint8_t>(
          reinterpret_cast<const uint8_t*>(kExec), std::strlen(kExec)),
      id,
      coord,
      tcp_out,
      changed);
  EXPECT_TRUE(changed);
  EXPECT_TRUE(exec_n > 40U);
  EXPECT_TRUE(coord.state().on);
  EXPECT_EQ(coord.state().brightness_pct, static_cast<uint8_t>(72));
  EXPECT_EQ(coord.state().color_temp_kelvin, static_cast<uint16_t>(3100));

  // Verify 4-byte big-endian length header equals body length
  const uint32_t declared_len =
      (static_cast<uint32_t>(tcp_out[0]) << 24U) |
      (static_cast<uint32_t>(tcp_out[1]) << 16U) |
      (static_cast<uint32_t>(tcp_out[2]) << 8U) |
      static_cast<uint32_t>(tcp_out[3]);
  EXPECT_EQ(declared_len + 4U, static_cast<uint32_t>(exec_n));

  // 3. RFC 6762 mDNS response & case-insensitive query matching (glamp_* + dlight.local)
  std::array<uint8_t, 512> mdns_pkt{};
  const size_t mdns_n = BuildGed7MdnsResponse(id, mdns_pkt);
  EXPECT_TRUE(mdns_n > 100U);
  EXPECT_TRUE(IsGed7MdnsQuery(
      std::span<const uint8_t>(mdns_pkt.data(), mdns_n), id));
  constexpr const char kLowerHostQuery[] =
      "\x00\x00\x00\x00\x00\x01\x00\x00\x00\x00\x00\x00"
      "\x0e" "glamp_fakedid1" "\x05" "local" "\x00";
  EXPECT_TRUE(IsGed7MdnsQuery(
      std::span<const uint8_t>(
          reinterpret_cast<const uint8_t*>(kLowerHostQuery),
          sizeof(kLowerHostQuery) - 1U),
      id));
  constexpr const char kDlightAliasQuery[] =
      "\x00\x00\x00\x00\x00\x01\x00\x00\x00\x00\x00\x00"
      "\x06" "dlight" "\x05" "local" "\x00";
  EXPECT_TRUE(IsGed7MdnsQuery(
      std::span<const uint8_t>(
          reinterpret_cast<const uint8_t*>(kDlightAliasQuery),
          sizeof(kDlightAliasQuery) - 1U),
      id));
}

TEST(RpcServiceTest, TouchGestureTrackerAndPresenceAutoWakeStateMachine) {
  TouchGestureTracker touch;
  EXPECT_EQ(touch.touch_seq(), static_cast<uint32_t>(0));
  touch.RecordPowerTap();
  EXPECT_EQ(touch.touch_seq(), static_cast<uint32_t>(1));
  EXPECT_EQ(touch.last_gesture(), TouchGesture::kPowerTap);
  touch.RecordBrightnessSlide(/*prev_bri=*/60, /*new_bri=*/10);
  EXPECT_EQ(touch.touch_seq(), static_cast<uint32_t>(2));
  EXPECT_EQ(touch.last_gesture(), TouchGesture::kSliderDown);
  touch.RecordBrightnessSlide(/*prev_bri=*/10, /*new_bri=*/80);
  EXPECT_EQ(touch.last_gesture(), TouchGesture::kSliderUp);

  PresenceAutoWakeEngine pres;
  PresenceConfig cfg{};
  cfg.enabled = true;
  cfg.rssi_threshold_dbm = -68;
  cfg.auto_off_timeout_ms = 10000U;
  pres.Configure(cfg);

  // Weak signal (-85 dBm < -68 dBm) ignored; strong signal (-60 dBm) wakes lamp!
  EXPECT_EQ(pres.ObserveSignal(1000, -85, /*lamp_currently_on=*/false),
            PresenceAction::kNone);
  EXPECT_EQ(pres.ObserveSignal(1500, -60, /*lamp_currently_on=*/false),
            PresenceAction::kWakeSunrise);
  EXPECT_TRUE(pres.is_present());

  // Manual power-off while present suppresses re-wake until user departs and returns!
  pres.NotifyManualPowerOff();
  EXPECT_EQ(pres.ObserveSignal(2000, -58, /*lamp_currently_on=*/false),
            PresenceAction::kNone);

  // User walks away for >= 10,000 ms -> departs (and if lamp were on, auto-powers off)
  EXPECT_EQ(pres.PollIdle(12500, /*lamp_currently_on=*/true),
            PresenceAction::kAutoPowerOff);
  EXPECT_FALSE(pres.is_present());

  // User sits back down at desk -> auto-wakes again!
  EXPECT_EQ(pres.ObserveSignal(15000, -62, /*lamp_currently_on=*/false),
            PresenceAction::kWakeSunrise);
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

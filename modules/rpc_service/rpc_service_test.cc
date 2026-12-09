// Copyright 2026 The open-dlight Authors
// SPDX-License-Identifier: Apache-2.0

#include "modules/rpc_service/rpc_service.h"

#include <array>
#include <cstring>
#include <string>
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
  id.ipv4[1] = 0;
  id.ipv4[2] = 2;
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
  // Undersized 256..280-byte buffers must fail closed (0U) without OOB writes!
  std::vector<uint8_t> tight_256(256U, 0U);
  std::vector<uint8_t> tight_280(280U, 0U);
  GoogleHomeIdentity id7 = id;
  std::snprintf(id7.device_id, sizeof(id7.device_id), "FAKEDID");
  EXPECT_EQ(BuildGed7MdnsResponse(id7, tight_256), static_cast<size_t>(0));
  EXPECT_EQ(BuildGed7MdnsResponse(id, tight_256), static_cast<size_t>(0));
  EXPECT_EQ(BuildGed7MdnsResponse(id, tight_280), static_cast<size_t>(0));

  std::array<uint8_t, 512> mdns_pkt{};
  const size_t mdns_n = BuildGed7MdnsResponse(id, mdns_pkt);
  EXPECT_TRUE(mdns_n > 100U);
  // RFC 6762 §6: mDNS response packets (QR=1) must NEVER be treated as queries!
  EXPECT_FALSE(IsGed7MdnsQuery(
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

TEST(RpcServiceTest, Wtc401TouchDecoderPowerOffAndSliderIsolation) {
  struct NullSink final : MegawinTxSink {
    bool SendMegawinFrame(std::span<const uint8_t>) noexcept override {
      return true;
    }
  } sink;
  DLightCoordinator coord(&sink);
  Wtc401TouchDecoder wtc;

  // 1. Lamp starts OFF. Touching sliders (or 0x00 / 0xFF SPI noise) while OFF
  // must NOT accidentally turn the lamp ON (matches stock Google v3.0.4).
  EXPECT_FALSE(coord.state().on);
  EXPECT_FALSE(wtc.Step(25, true, 0x00, false, 0xFF, coord.state()).has_update);
  EXPECT_FALSE(wtc.Step(25, true, 0xFF, false, 0xFF, coord.state()).has_update);
  EXPECT_FALSE(wtc.Step(25, true, 26, false, 0xFF, coord.state()).has_update);
  EXPECT_FALSE(wtc.Step(25, false, 0xFF, true, 20, coord.state()).has_update);
  (void)wtc.Step(50, false, 0xFF, false, 0xFF, coord.state());

  // 2. Tap Power Button (0x81 on CS0 while INT0==0) -> turns ON immediately!
  const auto on_tap = wtc.Step(25, true, 0x81, false, 0xFF, coord.state());
  EXPECT_TRUE(on_tap.has_update);
  EXPECT_TRUE(on_tap.toggle_power);
  EXPECT_TRUE(on_tap.on);
  (void)coord.NotifyLocalTouchState(
      on_tap.on, on_tap.slider_0_100, on_tap.brightness_pct);
  EXPECT_TRUE(coord.state().on);

  // Holding finger down on 0x81 must NOT re-toggle!
  for (int i = 0; i < 6; ++i) {
    EXPECT_FALSE(wtc.Step(25, true, 0x81, false, 0xFF, coord.state()).has_update);
  }
  // Finger lifts -> WTC401 deasserts INT0 high (int0_low=false) WITHOUT ever
  // sending 0xFF while INT0 was low! Wait past release + 300ms cooldown.
  for (int i = 0; i < 14; ++i) {
    EXPECT_FALSE(
        wtc.Step(25, false, 0xFF, false, 0xFF, coord.state()).has_update);
  }
  EXPECT_TRUE(coord.state().on);

  // 3. While ON, brightness slider (1..52) and Kelvin slider (1..52) adjust
  // smoothly with >=2 raw-count hysteresis and reject 0x00/0xFF.
  EXPECT_FALSE(wtc.Step(25, true, 0x00, false, 0xFF, coord.state()).has_update);
  const auto bri1 = wtc.Step(25, true, 44, false, 0xFF, coord.state());
  EXPECT_TRUE(bri1.has_update);
  EXPECT_TRUE(bri1.brightness_slid);
  EXPECT_TRUE(bri1.on);
  (void)coord.NotifyLocalTouchState(
      bri1.on, bri1.slider_0_100, bri1.brightness_pct);
  // +1 raw count jitter (45 vs 44) is filtered out by hysteresis
  EXPECT_FALSE(wtc.Step(25, true, 45, false, 0xFF, coord.state()).has_update);
  (void)wtc.Step(50, false, 0xFF, false, 0xFF, coord.state());

  // 4. CRITICAL BUG REPRO: Lamp is ON (even running an active Candle waveform),
  // user taps Power Button (grazing slider 50 on frame 1, hitting 0x81 on
  // frame 2, and grazing slider 50 again while lifting on frame 3, then INT0
  // goes high). Lamp MUST turn OFF and STAY OFF!
  (void)coord.StartWaveformFromHost(
      lighting::WaveformKind::kCandle, 2700, 75, 1800, 0);
  EXPECT_TRUE(coord.state().on);

  const auto approach = wtc.Step(25, true, 50, false, 0xFF, coord.state());
  if (approach.has_update) {
    (void)coord.NotifyLocalTouchState(
        approach.on, approach.slider_0_100, approach.brightness_pct);
  }
  EXPECT_TRUE(coord.state().on);

  const auto off_tap = wtc.Step(25, true, 0x81, false, 0xFF, coord.state());
  EXPECT_TRUE(off_tap.has_update);
  EXPECT_TRUE(off_tap.toggle_power);
  EXPECT_FALSE(off_tap.on);
  (void)coord.NotifyLocalTouchState(
      off_tap.on, off_tap.slider_0_100, off_tap.brightness_pct);
  EXPECT_FALSE(coord.state().on);
  EXPECT_EQ(coord.state().active_waveform, lighting::WaveformKind::kNone);

  // Grazing slider 50 during release or right after turning OFF must NOT wake!
  EXPECT_FALSE(wtc.Step(25, true, 50, false, 0xFF, coord.state()).has_update);
  for (int i = 0; i < 14; ++i) {
    EXPECT_FALSE(
        wtc.Step(25, false, 0xFF, false, 0xFF, coord.state()).has_update);
  }
  EXPECT_FALSE(coord.state().on);

  // 5. Stuck-INT0 thermal capacitance drift (>10s) triggers WTC401 re-baseline!
  bool saw_reinit = false;
  for (int i = 0; i < 410; ++i) {
    const auto st = wtc.Step(25, true, 30, false, 0xFF, coord.state());
    if (st.needs_reinit) {
      saw_reinit = true;
    }
  }
  EXPECT_TRUE(saw_reinit);
}

TEST(RpcServiceTest, Wtc401TouchDecoderLongUptimeAndFastTapResilience) {
  struct NullSink final : MegawinTxSink {
    bool SendMegawinFrame(std::span<const uint8_t>) noexcept override {
      return true;
    }
  } sink;
  DLightCoordinator coord(&sink);
  Wtc401TouchDecoder wtc;

  // 1. Multi-hour idle uptime (e.g. > 20 minutes / 1,200,000 ms) must NEVER
  // trigger spurious `needs_reinit` SPI bus teardowns while INT0/INT1 are idle.
  for (int i = 0; i < 1200; ++i) {
    const auto idle = wtc.Step(1000, false, 0xFF, false, 0xFF, coord.state());
    EXPECT_FALSE(idle.needs_reinit);
    EXPECT_FALSE(idle.has_update);
  }

  // 2. Multi-pad / firm-thumb key bitmask (e.g. 0x91 in 0x80..0xBF) toggles
  // power cleanly, whereas floating-MISO glitches (0xFE / 0xFF) are rejected.
  EXPECT_FALSE(wtc.Step(20, true, 0xFE, false, 0xFF, coord.state()).has_update);
  const auto thumb_on = wtc.Step(20, true, 0x91, false, 0xFF, coord.state());
  EXPECT_TRUE(thumb_on.has_update);
  EXPECT_TRUE(thumb_on.toggle_power);
  EXPECT_TRUE(thumb_on.on);
  (void)coord.NotifyLocalTouchState(
      thumb_on.on, thumb_on.slider_0_100, thumb_on.brightness_pct);
  for (int i = 0; i < 20; ++i) {
    (void)wtc.Step(20, false, 0xFF, false, 0xFF, coord.state());
  }

  // 3. Even if INT1 (color-temp chip) hits the 10,000 ms stuck-INT watchdog
  // boundary on the exact tick the user taps Power on CS0 (0x81), the power
  // tap MUST NOT be swallowed!
  for (int i = 0; i < 399; ++i) {
    (void)wtc.Step(25, false, 0xFF, true, 25, coord.state());
  }
  const auto boundary_tap = wtc.Step(25, true, 0x81, true, 25, coord.state());
  EXPECT_TRUE(boundary_tap.has_update);
  EXPECT_TRUE(boundary_tap.toggle_power);
  EXPECT_FALSE(boundary_tap.on);
  (void)coord.NotifyLocalTouchState(
      boundary_tap.on, boundary_tap.slider_0_100, boundary_tap.brightness_pct);
  EXPECT_FALSE(coord.state().on);

  // 4. Operational regressions: string commandId 0x0741 parity, TCP Kelvin
  // overflow clamping, Presence disable/re-enable reset, and 11s active drag.
  {
    CaptureSink jsink;
    DLightCoordinator jcoord(&jsink);
    constexpr const char* kStrQuery =
        "{\"commandId\":\"1700_a1b2\",\"commandType\":\"QUERY_DEVICE_STATES\"}";
    std::array<uint8_t, 96> jpref{};
    const size_t plen = megawin::EncodeLengthPrefixedPayload(
        std::span<const uint8_t>(
            reinterpret_cast<const uint8_t*>(kStrQuery),
            std::strlen(kStrQuery)),
        jpref);
    std::array<uint8_t, 128> jfrm{};
    const size_t fn = megawin::EncodeFrame(
        megawin::kOpcodeSendEsp32Json,
        std::span<const uint8_t>(jpref.data(), plen),
        0x51,
        jfrm);
    (void)jcoord.OnMegawinRxBytes(std::span<const uint8_t>(jfrm.data(), fn));
    megawin::StreamDecoder dec;
    megawin::FrameView fv{};
    bool got_frame = false;
    for (uint8_t b : jsink.sent) {
      if (dec.PushByte(b, fv)) {
        got_frame = true;
      }
    }
    EXPECT_TRUE(got_frame);
    std::span<const uint8_t> reply_json{};
    EXPECT_TRUE(megawin::DecodeLengthPrefixedPayload(
        std::span<const uint8_t>(fv.payload, fv.payload_len), reply_json));
    const std::string reply_s(
        reinterpret_cast<const char*>(reply_json.data()), reply_json.size());
    EXPECT_TRUE(reply_s.find("\"commandId\":\"1700_a1b2\"") != std::string::npos);
    EXPECT_TRUE(reply_s.find("\"status\":\"SUCCESS\"") != std::string::npos);
    EXPECT_TRUE(reply_s.find("\"temperature\":4000") != std::string::npos);

    GoogleHomeIdentity gh_id{};
    std::snprintf(gh_id.device_id, sizeof(gh_id.device_id), "FAKEDID1");
    std::array<uint8_t, 384> gh_out{};
    bool gh_changed = false;
    constexpr const char* kHugeKelvin =
        "{\"commandId\":\"c2\",\"deviceId\":\"FAKEDID1\",\"commandType\":\"EXECUTE\","
        "\"commands\":[{\"color\":{\"temperature\":70000}}]}";
    const size_t ghn = HandleGoogleHomeTcpRequest(
        std::span<const uint8_t>(
            reinterpret_cast<const uint8_t*>(kHugeKelvin),
            std::strlen(kHugeKelvin)),
        gh_id,
        jcoord,
        gh_out,
        gh_changed);
    EXPECT_TRUE(ghn > 0U);
    EXPECT_EQ(jcoord.state().color_temp_kelvin, static_cast<uint16_t>(6000));

    PresenceAutoWakeEngine pres;
    PresenceConfig pcfg{};
    pcfg.enabled = true;
    pcfg.auto_off_timeout_ms = 10000U;
    pres.Configure(pcfg);
    (void)pres.ObserveSignal(1000, -55, /*lamp_currently_on=*/false);
    EXPECT_TRUE(pres.is_present());
    pcfg.enabled = false;
    pres.Configure(pcfg);
    EXPECT_FALSE(pres.is_present());
    pcfg.enabled = true;
    pres.Configure(pcfg);
    EXPECT_EQ(pres.PollIdle(30000, /*lamp_currently_on=*/true),
              PresenceAction::kNone);
  }

  for (int i = 0; i < 20; ++i) {
    (void)wtc.Step(25, false, 0xFF, false, 0xFF, coord.state());
  }
  const auto wake_tap = wtc.Step(25, true, 0x81, false, 0xFF, coord.state());
  (void)coord.NotifyLocalTouchState(
      wake_tap.on, wake_tap.slider_0_100, wake_tap.brightness_pct);
  for (int i = 0; i < 20; ++i) {
    (void)wtc.Step(25, false, 0xFF, false, 0xFF, coord.state());
  }
  for (int i = 0; i < 450; ++i) {
    const uint8_t pos = static_cast<uint8_t>(10 + ((i % 10) * 3));
    const auto drag = wtc.Step(25, true, pos, false, 0xFF, coord.state());
    EXPECT_FALSE(drag.needs_reinit);
    if (drag.has_update) {
      (void)coord.NotifyLocalTouchState(
          drag.on, drag.slider_0_100, drag.brightness_pct);
    }
  }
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

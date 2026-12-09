// Copyright 2026 The open-dlight Authors
// SPDX-License-Identifier: Apache-2.0
//
// Pigweed RPC & standalone 0x55AA UART coordinator bridging host/agent commands,
// physical touch inputs, and Megawin MG84FL54BD USB HID frames.

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>

#include "modules/lighting_engine/lighting_engine.h"
#include "modules/megawin_codec/megawin_codec.h"

namespace open_dlight::rpc {

inline constexpr const char* kOpenDLightVersion = "0.5.3";
inline constexpr uint8_t kOpenDLightVerMajor = 0U;
inline constexpr uint8_t kOpenDLightVerMinor = 5U;
inline constexpr uint8_t kOpenDLightVerPatch = 3U;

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
    return pending_verify_.load(std::memory_order_acquire);
  }

  void Arm(bool pending_verify, uint32_t deadline_ms = 60000U) noexcept {
    deadline_ms_ = deadline_ms;
    pending_verify_.store(pending_verify, std::memory_order_release);
  }

  bool ConfirmImage() noexcept;
  bool PollElapsed(uint32_t elapsed_ms) noexcept;

 private:
  BootPartitionControl* control_;
  std::atomic<bool> pending_verify_;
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
  void SetDeviceIdentity(const char* device_id,
                         const char* hw_version) noexcept;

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
  char device_id_[24] = "";
  char hw_version_[8] = "1.2";
};

struct GoogleHomeIdentity {
  char device_id[24] = "";       // `GL_DID` from `factory_nvs` `google_cfg`
  char mac_hex12[13] = "000000000000";  // `GL_MAC` uppercase 12-hex
  char hw_version[8] = "1.2";
  char sw_version[16] = "3.0.4";
  uint8_t ipv4[4] = {0, 0, 0, 0};
};

// Validates the 40-byte Nest Speaker UDP :9478 discovery probe
// ("476f6f676c654e50455f457269635f5761796e65") and writes the exact unframed
// JSON reply sent to <sender_ip>:9487. Returns 0 if `probe` does not match.
[[nodiscard]] size_t HandleGoogleHomeUdpProbe(
    std::span<const uint8_t> probe,
    const GoogleHomeIdentity& id,
    std::span<uint8_t> out_json) noexcept;

// Processes a raw UTF-8 JSON request on TCP :3333 (`QUERY_DEVICE_INFO`,
// `QUERY_DEVICE_STATES`, `EXECUTE`, `UPDATE`), validating `deviceId == id.device_id`
// fail-closed and writing the 4-byte big-endian length-prefixed JSON reply.
[[nodiscard]] size_t HandleGoogleHomeTcpRequest(
    std::span<const uint8_t> req_json,
    const GoogleHomeIdentity& id,
    DLightCoordinator& coordinator,
    std::span<uint8_t> out_framed,
    bool& out_state_changed,
    bool* out_is_update = nullptr) noexcept;

// Builds an RFC 6762 mDNS response packet advertising:
//   - PTR `_ged7._tcp.local.` -> `GLAMP_<device_id>._ged7._tcp.local.`
//   - SRV `GLAMP_<device_id>._ged7._tcp.local.` -> port 80 `GLAMP_<device_id>.local.`
//   - TXT `HW=...`, `MAC=...`, `FW=...`, `Model=GLAMP001`
//   - A   `GLAMP_<device_id>.local.` -> `id.ipv4`
[[nodiscard]] size_t BuildGed7MdnsResponse(
    const GoogleHomeIdentity& id,
    std::span<uint8_t> out_pkt) noexcept;

[[nodiscard]] bool IsGed7MdnsQuery(std::span<const uint8_t> pkt,
                                   const GoogleHomeIdentity& id) noexcept;

enum class TouchGesture : uint8_t {
  kNone = 0,
  kPowerTap = 1,
  kSliderUp = 2,
  kSliderDown = 3,
  kPinholeTap = 4,
};

[[nodiscard]] const char* TouchGestureName(TouchGesture g) noexcept;

class TouchGestureTracker {
 public:
  void RecordPowerTap() noexcept;
  void RecordPinholeTap() noexcept;
  void RecordBrightnessSlide(uint8_t prev_bri, uint8_t new_bri) noexcept;
  void RecordKelvinSlide(uint8_t prev_slider, uint8_t new_slider) noexcept;
  void RecordSimulated(TouchGesture g) noexcept;

  [[nodiscard]] uint32_t touch_seq() const noexcept { return touch_seq_; }
  [[nodiscard]] TouchGesture last_gesture() const noexcept {
    return last_gesture_;
  }

 private:
  uint32_t touch_seq_ = 0;
  TouchGesture last_gesture_ = TouchGesture::kNone;
};

struct Wtc401TouchOutput {
  bool has_update = false;
  bool toggle_power = false;
  bool brightness_slid = false;
  bool needs_reinit = false;
  bool on = false;
  uint8_t slider_0_100 = 0U;
  uint8_t brightness_pct = 0U;
};

// Pure deterministic decoder for the dual Wincom WTC401 SPI capacitive touch
// controllers on GED7 hw_rev 1.2 (`CS0/INT0` = Power Key + Brightness Slider;
// `CS1/INT1` = Color-Temperature Slider).
class Wtc401TouchDecoder {
 public:
  Wtc401TouchOutput Step(uint32_t dt_ms,
                         bool int0_low,
                         uint8_t spi0_byte,
                         bool int1_low,
                         uint8_t spi1_byte,
                         const lighting::ComputedState& cur) noexcept;

 private:
  bool power_key_latched_ = false;
  uint32_t release_clear_ms_ = 0U;
  uint32_t idle_spi_ms_ = 0U;
  uint32_t power_cooldown_ms_ = 0U;
  uint32_t int_stuck_ms_ = 0U;
  uint8_t last_raw0_ = 0xFFU;
  uint8_t last_raw1_ = 0xFFU;
};

struct PresenceConfig {
  bool enabled = false;
  int8_t rssi_threshold_dbm = -68;
  uint32_t auto_off_timeout_ms = 600000U;  // 10 minutes
  uint16_t wake_kelvin = 4500U;
  uint8_t wake_brightness_pct = 75U;
  char ble_filter[32] = "";   // Device name or UUID hex substring (Android BLE)
  char phone_ip[20] = "";     // Optional zero-app Android LAN IP (e.g. 192.0.2.x)
};

enum class PresenceAction : uint8_t {
  kNone = 0,
  kWakeSunrise = 1,
  kAutoPowerOff = 2,
};

class PresenceAutoWakeEngine {
 public:
  void Configure(const PresenceConfig& cfg) noexcept {
    if (!cfg.enabled || !cfg_.enabled) {
      present_ = false;
      suppressed_until_departure_ = false;
    }
    cfg_ = cfg;
  }
  [[nodiscard]] const PresenceConfig& config() const noexcept { return cfg_; }
  [[nodiscard]] bool is_present() const noexcept { return present_; }
  [[nodiscard]] int8_t last_rssi_dbm() const noexcept { return last_rssi_dbm_; }

  // Notify when the user manually turns the lamp OFF while present so we don't
  // immediately re-wake until they leave and return.
  void NotifyManualPowerOff() noexcept;

  PresenceAction ObserveSignal(uint64_t now_ms,
                               int8_t rssi_dbm,
                               bool lamp_currently_on) noexcept;

  PresenceAction PollIdle(uint64_t now_ms, bool lamp_currently_on) noexcept;

 private:
  PresenceConfig cfg_{};
  bool present_ = false;
  bool suppressed_until_departure_ = false;
  int8_t last_rssi_dbm_ = -127;
  uint64_t last_seen_ms_ = 0;
};

}  // namespace open_dlight::rpc

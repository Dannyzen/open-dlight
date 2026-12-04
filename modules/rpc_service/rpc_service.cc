// Copyright 2026 The open-dlight Authors
// SPDX-License-Identifier: Apache-2.0

#include "modules/rpc_service/rpc_service.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>

namespace open_dlight::rpc {
namespace {

bool SpanContains(std::span<const uint8_t> hay, const char* needle) noexcept {
  const size_t nlen = std::strlen(needle);
  if (nlen == 0U || hay.size() < nlen) {
    return false;
  }
  for (size_t i = 0; i + nlen <= hay.size(); ++i) {
    if (std::memcmp(hay.data() + i, needle, nlen) == 0) {
      return true;
    }
  }
  return false;
}

uint32_t ParseCommandId(std::span<const uint8_t> json_body) noexcept {
  constexpr const char* kKey = "\"commandId\"";
  const size_t klen = std::strlen(kKey);
  if (json_body.size() < klen) {
    return 0U;
  }
  for (size_t i = 0; i + klen < json_body.size(); ++i) {
    if (std::memcmp(json_body.data() + i, kKey, klen) == 0) {
      size_t p = i + klen;
      while (p < json_body.size() &&
             (json_body[p] == ' ' || json_body[p] == ':' || json_body[p] == '\t')) {
        ++p;
      }
      uint32_t val = 0U;
      while (p < json_body.size() && json_body[p] >= '0' && json_body[p] <= '9') {
        val = val * 10U + static_cast<uint32_t>(json_body[p] - '0');
        ++p;
      }
      return val;
    }
  }
  return 0U;
}

}  // namespace

const lighting::ComputedState& DLightCoordinator::SetStateFromHost(
    const lighting::StatePatch& patch) noexcept {
  const auto& updated = engine_.ApplyPatch(patch);
  const std::array<uint8_t, 3> payload = {
      static_cast<uint8_t>(updated.on ? 1U : 0U),
      updated.slider_0_100,
      updated.brightness_pct,
  };
  EmitFrame(megawin::kOpcodeSetState, payload, next_seq_++);
  return updated;
}

const lighting::ComputedState& DLightCoordinator::StartWaveformFromHost(
    lighting::WaveformKind kind,
    uint16_t target_kelvin,
    uint8_t peak_brightness_pct,
    uint32_t period_ms,
    uint16_t cycles) noexcept {
  return engine_.StartWaveform(
      kind, target_kelvin, peak_brightness_pct, period_ms, cycles);
}

const lighting::ComputedState& DLightCoordinator::Tick(
    uint32_t dt_ms) noexcept {
  return engine_.Tick(dt_ms);
}

const lighting::ComputedState& DLightCoordinator::NotifyLocalTouchState(
    bool on,
    uint8_t slider_0_100,
    uint8_t brightness_pct) noexcept {
  const auto& updated =
      engine_.ApplyMegawinTelemetry(on, slider_0_100, brightness_pct);
  const std::array<uint8_t, 3> payload = {
      static_cast<uint8_t>(updated.on ? 1U : 0U),
      updated.slider_0_100,
      updated.brightness_pct,
  };
  EmitFrame(megawin::kOpcodeEventState, payload, next_seq_++);
  return updated;
}

void DLightCoordinator::SetMacHex12(const char* mac_hex12) noexcept {
  if (mac_hex12 == nullptr) {
    return;
  }
  for (size_t i = 0; i < 12U; ++i) {
    if (mac_hex12[i] == '\0') {
      return;
    }
  }
  std::memcpy(mac_hex12_, mac_hex12, 12U);
  mac_hex12_[12] = '\0';
}

void DLightCoordinator::EmitFrame(uint16_t opcode,
                                  std::span<const uint8_t> payload,
                                  uint8_t seq) noexcept {
  if (tx_sink_ == nullptr) {
    return;
  }
  std::array<uint8_t, megawin::kMaxFrameSize> frame_buf{};
  const size_t n = megawin::EncodeFrame(opcode, payload, seq, frame_buf);
  if (n > 0U) {
    (void)tx_sink_->SendMegawinFrame(
        std::span<const uint8_t>(frame_buf.data(), n));
  }
}

void DLightCoordinator::HandleFrame(const megawin::FrameView& frame,
                                    bool& state_updated) noexcept {
  switch (frame.opcode) {
    case megawin::kOpcodePing:
    case megawin::kOpcodeStartTelemetry:
    case megawin::kOpcodeSetPwmLut:
    case megawin::kOpcodeCommitPwmLut: {
      EmitFrame(megawin::kOpcodeAck, {}, frame.seq);
      break;
    }
    case megawin::kOpcodeGetInfo: {
      if (frame.payload_len == 0U) {
        std::array<uint8_t, 96> info_pl{};
        // 7-byte header: version 0.2.0, hw 1.2
        const std::array<uint8_t, 7> hdr = {
            0x01, 0x00, 0x02, 0x00, 0x01, 0x02, 0x00};
        std::memcpy(info_pl.data(), hdr.data(), hdr.size());
        size_t off = hdr.size();
        auto append_lp = [&](const char* s) {
          const size_t slen = std::strlen(s);
          info_pl[off++] = static_cast<uint8_t>(slen);
          std::memcpy(info_pl.data() + off, s, slen);
          off += slen;
        };
        append_lp("GLAMP001");
        append_lp("OPEN-DLIGHT");
        append_lp("open-dlight");
        append_lp(&mac_hex12_[6]);
        append_lp("open-dlight-standalone");
        append_lp(mac_hex12_);
        EmitFrame(megawin::kOpcodeGetInfo,
                  std::span<const uint8_t>(info_pl.data(), off),
                  frame.seq);
      }
      break;
    }
    case megawin::kOpcodeSetState: {
      if (frame.payload_len == 3U) {
        (void)engine_.ApplyMegawinTelemetry(
            frame.payload[0] != 0U, frame.payload[1], frame.payload[2]);
        state_updated = true;
        EmitFrame(megawin::kOpcodeAck, {}, frame.seq);
      }
      break;
    }
    case megawin::kOpcodeGetState: {
      if (frame.payload_len == 3U) {
        // Companion mode: incoming 3-byte state reply
        (void)engine_.ApplyMegawinTelemetry(
            frame.payload[0] != 0U, frame.payload[1], frame.payload[2]);
        state_updated = true;
      } else if (frame.payload_len == 0U) {
        // Standalone mode: USB host querying current lamp state
        const auto& st = engine_.state();
        const std::array<uint8_t, 3> reply = {
            static_cast<uint8_t>(st.on ? 1U : 0U),
            st.slider_0_100,
            st.brightness_pct,
        };
        EmitFrame(megawin::kOpcodeGetState, reply, frame.seq);
      }
      break;
    }
    case megawin::kOpcodeEventState: {
      if (frame.payload_len == 3U) {
        (void)engine_.ApplyMegawinTelemetry(
            frame.payload[0] != 0U, frame.payload[1], frame.payload[2]);
        state_updated = true;
      }
      break;
    }
    case megawin::kOpcodeGetPwmLut: {
      if (frame.payload_len >= 1U) {
        const uint8_t table_id = frame.payload[0];
        std::array<uint8_t, 401> lut_payload{};
        lut_payload[0] = table_id;
        // Synthesize 14W-safe 100-step curve for requested table (0=6000K..34=2600K)
        const uint8_t clamped_tid = std::min<uint8_t>(table_id, 34U);
        const uint16_t k = static_cast<uint16_t>(6000U - clamped_tid * 100U);
        lighting::LightingEngine tmp;
        for (uint8_t step = 1; step <= 100U; ++step) {
          lighting::StatePatch p{};
          p.has_on = true;
          p.on = true;
          p.has_brightness = true;
          p.brightness_pct = step;
          p.has_kelvin = true;
          p.color_temp_kelvin = table_id <= 34U ? k : 4000U;
          const auto s = tmp.ApplyPatch(p);
          const uint16_t w = table_id <= 34U ? s.warm_pwm_permille : 0U;
          const uint16_t c = table_id <= 34U ? s.cool_pwm_permille : 0U;
          const size_t base = 1U + static_cast<size_t>(step - 1U) * 4U;
          lut_payload[base] = static_cast<uint8_t>((w >> 8U) & 0xFFU);
          lut_payload[base + 1U] = static_cast<uint8_t>(w & 0xFFU);
          lut_payload[base + 2U] = static_cast<uint8_t>((c >> 8U) & 0xFFU);
          lut_payload[base + 3U] = static_cast<uint8_t>(c & 0xFFU);
        }
        EmitFrame(megawin::kOpcodeGetPwmLut, lut_payload, frame.seq);
      }
      break;
    }
    case megawin::kOpcodeSendEsp32Json: {
      std::span<const uint8_t> body{};
      if (megawin::DecodeLengthPrefixedPayload(
              std::span<const uint8_t>(frame.payload, frame.payload_len),
              body)) {
        const uint32_t cmd_id = ParseCommandId(body);
        char json_out[256]{};
        int jlen = 0;
        if (SpanContains(body, "QUERY_DEVICE_STATES")) {
          const auto& st = engine_.state();
          jlen = std::snprintf(
              json_out,
              sizeof(json_out),
              "{\"commandId\":%lu,\"states\":{\"on\":%s,\"brightness\":%u,"
              "\"color\":{\"temperatureK\":%u}}}",
              static_cast<unsigned long>(cmd_id),
              st.on ? "true" : "false",
              static_cast<unsigned>(st.brightness_pct),
              static_cast<unsigned>(st.color_temp_kelvin));
        } else {
          jlen = std::snprintf(
              json_out,
              sizeof(json_out),
              "{\"commandId\":%lu,\"hwVersion\":\"1.2\",\"swVersion\":"
              "\"open-dlight-0.2.0\",\"model\":\"GLAMP001\"}",
              static_cast<unsigned long>(cmd_id));
        }
        if (jlen > 0) {
          std::array<uint8_t, 264> prefixed{};
          const size_t plen = megawin::EncodeLengthPrefixedPayload(
              std::span<const uint8_t>(
                  reinterpret_cast<const uint8_t*>(json_out),
                  static_cast<size_t>(jlen)),
              prefixed);
          if (plen > 0U) {
            EmitFrame(megawin::kOpcodeEsp32JsonOrLog,
                      std::span<const uint8_t>(prefixed.data(), plen),
                      frame.seq);
          }
        }
      }
      break;
    }
    case megawin::kOpcodeRebootEsp32: {
      EmitFrame(megawin::kOpcodeAck, {}, frame.seq);
      if (sys_control_ != nullptr) {
        sys_control_->RebootDevice();
      }
      break;
    }
    default:
      break;
  }
}

bool DLightCoordinator::OnMegawinRxBytes(
    std::span<const uint8_t> rx_bytes) noexcept {
  bool state_updated = false;
  megawin::FrameView frame{};
  for (const uint8_t byte : rx_bytes) {
    if (decoder_.PushByte(byte, frame) && frame.crc_valid) {
      HandleFrame(frame, state_updated);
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

// Copyright 2026 The open-dlight Authors
// SPDX-License-Identifier: Apache-2.0

#include "modules/rpc_service/rpc_service.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>

namespace open_dlight::rpc {
namespace {

char LowerAscii(uint8_t c) noexcept {
  return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32U)
                                : static_cast<char>(c);
}

bool SpanContainsCaseInsensitive(std::span<const uint8_t> hay,
                                 const char* needle) noexcept {
  const size_t nlen = std::strlen(needle);
  if (nlen == 0U || hay.size() < nlen) {
    return false;
  }
  for (size_t i = 0; i + nlen <= hay.size(); ++i) {
    bool match = true;
    for (size_t j = 0; j < nlen; ++j) {
      if (LowerAscii(hay[i + j]) !=
          LowerAscii(static_cast<uint8_t>(needle[j]))) {
        match = false;
        break;
      }
    }
    if (match) {
      return true;
    }
  }
  return false;
}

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

bool ExtractJsonStringField(std::span<const uint8_t> json,
                            const char* key_with_quotes,
                            char* out,
                            size_t out_cap) noexcept {
  if (out_cap == 0U) {
    return false;
  }
  out[0] = '\0';
  const size_t klen = std::strlen(key_with_quotes);
  if (json.size() < klen + 3U) {
    return false;
  }
  for (size_t i = 0; i + klen < json.size(); ++i) {
    if (std::memcmp(json.data() + i, key_with_quotes, klen) == 0) {
      size_t p = i + klen;
      while (p < json.size() &&
             (json.data()[p] == ' ' || json.data()[p] == ':' ||
              json.data()[p] == '\t')) {
        ++p;
      }
      if (p >= json.size() || json.data()[p] != '"') {
        return false;
      }
      ++p;
      size_t w = 0U;
      while (p < json.size() && json.data()[p] != '"' && w + 1U < out_cap) {
        const uint8_t ch = json.data()[p++];
        if (ch < 0x20U || ch == '\\') {
          out[0] = '\0';
          return false;
        }
        out[w++] = static_cast<char>(ch);
      }
      out[w] = '\0';
      return p < json.size() && json.data()[p] == '"';
    }
  }
  return false;
}

bool ExtractJsonIntAfterKey(std::span<const uint8_t> json,
                            const char* key_with_quotes,
                            uint32_t& out_val) noexcept {
  const size_t klen = std::strlen(key_with_quotes);
  if (json.size() < klen + 2U) {
    return false;
  }
  for (size_t i = 0; i + klen < json.size(); ++i) {
    if (std::memcmp(json.data() + i, key_with_quotes, klen) == 0) {
      size_t p = i + klen;
      while (p < json.size() &&
             (json.data()[p] == ' ' || json.data()[p] == ':' ||
              json.data()[p] == '\t')) {
        ++p;
      }
      if (p >= json.size() || json.data()[p] < '0' || json.data()[p] > '9') {
        return false;
      }
      uint32_t v = 0U;
      while (p < json.size() && json.data()[p] >= '0' && json.data()[p] <= '9') {
        v = v * 10U + static_cast<uint32_t>(json.data()[p] - '0');
        ++p;
      }
      out_val = v;
      return true;
    }
  }
  return false;
}

bool ExtractJsonBoolAfterKey(std::span<const uint8_t> json,
                             const char* key_with_quotes,
                             bool& out_val) noexcept {
  const size_t klen = std::strlen(key_with_quotes);
  if (json.size() < klen + 5U) {
    return false;
  }
  for (size_t i = 0; i + klen < json.size(); ++i) {
    if (std::memcmp(json.data() + i, key_with_quotes, klen) == 0) {
      size_t p = i + klen;
      while (p < json.size() &&
             (json.data()[p] == ' ' || json.data()[p] == ':' ||
              json.data()[p] == '\t')) {
        ++p;
      }
      if (p + 4U <= json.size() &&
          std::memcmp(json.data() + p, "true", 4U) == 0) {
        out_val = true;
        return true;
      }
      if (p + 5U <= json.size() &&
          std::memcmp(json.data() + p, "false", 5U) == 0) {
        out_val = false;
        return true;
      }
    }
  }
  return false;
}

bool WriteDnsLabels(std::span<uint8_t> buf,
                    size_t& pos,
                    std::initializer_list<const char*> labels) noexcept {
  for (const char* lbl : labels) {
    const size_t len = std::strlen(lbl);
    if (len == 0U || len > 63U || pos + 1U + len >= buf.size()) {
      return false;
    }
    buf[pos++] = static_cast<uint8_t>(len);
    std::memcpy(buf.data() + pos, lbl, len);
    pos += len;
  }
  if (pos >= buf.size()) {
    return false;
  }
  buf[pos++] = 0U;
  return true;
}

bool WriteBe16(std::span<uint8_t> buf, size_t& pos, uint16_t v) noexcept {
  if (pos + 2U > buf.size()) {
    return false;
  }
  buf[pos++] = static_cast<uint8_t>((v >> 8U) & 0xFFU);
  buf[pos++] = static_cast<uint8_t>(v & 0xFFU);
  return true;
}

bool WriteBe32(std::span<uint8_t> buf, size_t& pos, uint32_t v) noexcept {
  if (pos + 4U > buf.size()) {
    return false;
  }
  buf[pos++] = static_cast<uint8_t>((v >> 24U) & 0xFFU);
  buf[pos++] = static_cast<uint8_t>((v >> 16U) & 0xFFU);
  buf[pos++] = static_cast<uint8_t>((v >> 8U) & 0xFFU);
  buf[pos++] = static_cast<uint8_t>(v & 0xFFU);
  return true;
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
  for (size_t i = 0; i < 12U; ++i) {
    const char c = mac_hex12[i];
    mac_hex12_[i] = (c >= 'a' && c <= 'z') ? static_cast<char>(c - 32) : c;
  }
  mac_hex12_[12] = '\0';
}

void DLightCoordinator::SetDeviceIdentity(const char* device_id,
                                          const char* hw_version) noexcept {
  if (device_id != nullptr && device_id[0] != '\0') {
    (void)std::snprintf(device_id_, sizeof(device_id_), "%s", device_id);
  }
  if (hw_version != nullptr && hw_version[0] != '\0') {
    (void)std::snprintf(hw_version_, sizeof(hw_version_), "%s", hw_version);
  }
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
        std::array<uint8_t, 128> info_pl{};
        uint8_t hw_maj = 1U;
        uint8_t hw_min = 2U;
        if (hw_version_[0] >= '0' && hw_version_[0] <= '9') {
          hw_maj = static_cast<uint8_t>(hw_version_[0] - '0');
          if (hw_version_[1] == '.' && hw_version_[2] >= '0' &&
              hw_version_[2] <= '9') {
            hw_min = static_cast<uint8_t>(hw_version_[2] - '0');
          }
        }
        const std::array<uint8_t, 7> hdr = {
            0x01,
            kOpenDLightVerMajor,
            kOpenDLightVerMinor,
            kOpenDLightVerPatch,
            hw_maj,
            hw_min,
            0x00};
        std::memcpy(info_pl.data(), hdr.data(), hdr.size());
        size_t off = hdr.size();
        auto append_lp = [&](const char* s) {
          const size_t slen = std::min<size_t>(std::strlen(s), 31U);
          info_pl[off++] = static_cast<uint8_t>(slen);
          std::memcpy(info_pl.data() + off, s, slen);
          off += slen;
        };
        const char* did =
            (device_id_[0] != '\0') ? device_id_ : &mac_hex12_[6];
        append_lp("GLAMP001");
        append_lp("OPEN-DLIGHT");
        append_lp("open-dlight");
        append_lp(&mac_hex12_[6]);
        append_lp(did);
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
        char cmd_id[48]{};
        if (!ExtractJsonStringField(body, "\"commandId\"", cmd_id, sizeof(cmd_id))) {
          const uint32_t num_id = ParseCommandId(body);
          (void)std::snprintf(
              cmd_id, sizeof(cmd_id), "%lu", static_cast<unsigned long>(num_id));
        }
        const char* did =
            (device_id_[0] != '\0') ? device_id_ : "open-dlight-standalone";
        char json_out[288]{};
        int jlen = 0;
        if (SpanContains(body, "QUERY_DEVICE_STATES")) {
          const auto& st = engine_.state();
          jlen = std::snprintf(
              json_out,
              sizeof(json_out),
              "{\"commandId\":\"%s\",\"deviceId\":\"%s\",\"status\":\"SUCCESS\","
              "\"states\":{\"on\":%s,\"brightness\":%u,"
              "\"color\":{\"temperature\":%u}}}",
              cmd_id,
              did,
              st.on ? "true" : "false",
              static_cast<unsigned>(st.brightness_pct),
              static_cast<unsigned>(st.color_temp_kelvin));
        } else {
          jlen = std::snprintf(
              json_out,
              sizeof(json_out),
              "{\"commandId\":\"%s\",\"deviceId\":\"%s\",\"status\":\"SUCCESS\","
              "\"hwVersion\":\"%s\",\"swVersion\":\"open-dlight-%s\","
              "\"deviceModel\":\"GLAMP001\",\"model\":\"GLAMP001\"}",
              cmd_id,
              did,
              hw_version_,
              kOpenDLightVersion);
        }
        if (jlen > 0 && static_cast<size_t>(jlen) < sizeof(json_out)) {
          std::array<uint8_t, 296> prefixed{};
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
  if (!pending_verify_.load(std::memory_order_acquire)) {
    return true;
  }
  if (control_ != nullptr && control_->MarkCurrentSlotValid()) {
    pending_verify_.store(false, std::memory_order_release);
    return true;
  }
  return false;
}

bool OtaRollbackGuard::PollElapsed(uint32_t elapsed_ms) noexcept {
  if (!pending_verify_.load(std::memory_order_acquire) ||
      elapsed_ms < deadline_ms_) {
    return false;
  }
  if (!pending_verify_.exchange(false, std::memory_order_acq_rel)) {
    return false;
  }
  if (control_ != nullptr) {
    return control_->RollbackToPreviousSlotAndReboot();
  }
  return false;
}

size_t HandleGoogleHomeUdpProbe(std::span<const uint8_t> probe,
                                const GoogleHomeIdentity& id,
                                std::span<uint8_t> out_json) noexcept {
  constexpr const char* kExpected = "476f6f676c654e50455f457269635f5761796e65";
  const size_t kLen = std::strlen(kExpected);
  // Trim optional trailing CR/LF/NUL on UDP probe
  size_t trimmed = probe.size();
  while (trimmed > 0U &&
         (probe[trimmed - 1U] == '\0' || probe[trimmed - 1U] == '\r' ||
          probe[trimmed - 1U] == '\n')) {
    --trimmed;
  }
  if (trimmed != kLen || std::memcmp(probe.data(), kExpected, kLen) != 0 ||
      id.device_id[0] == '\0') {
    return 0U;
  }
  const int n = std::snprintf(
      reinterpret_cast<char*>(out_json.data()),
      out_json.size(),
      "{\"deviceId\":\"%s\",\"swVersion\":\"%s\",\"hwVersion\":\"%s\","
      "\"deviceModel\":\"GLAMP001\"}",
      id.device_id,
      id.sw_version,
      id.hw_version);
  if (n <= 0 || static_cast<size_t>(n) >= out_json.size()) {
    return 0U;
  }
  return static_cast<size_t>(n);
}

size_t HandleGoogleHomeTcpRequest(std::span<const uint8_t> req_json,
                                  const GoogleHomeIdentity& id,
                                  DLightCoordinator& coordinator,
                                  std::span<uint8_t> out_framed,
                                  bool& out_state_changed,
                                  bool* out_is_update) noexcept {
  out_state_changed = false;
  if (out_is_update != nullptr) {
    *out_is_update = false;
  }
  if (id.device_id[0] == '\0' || out_framed.size() < 64U) {
    return 0U;
  }

  char req_did[32]{};
  if (!ExtractJsonStringField(req_json, "\"deviceId\"", req_did, sizeof(req_did)) ||
      std::strcmp(req_did, id.device_id) != 0) {
    return 0U;
  }

  char cmd_id[48]{};
  if (!ExtractJsonStringField(req_json, "\"commandId\"", cmd_id, sizeof(cmd_id))) {
    const uint32_t num_id = ParseCommandId(req_json);
    (void)std::snprintf(cmd_id, sizeof(cmd_id), "%lu", static_cast<unsigned long>(num_id));
  }

  char cmd_type[32]{};
  if (!ExtractJsonStringField(req_json, "\"commandType\"", cmd_type, sizeof(cmd_type))) {
    return 0U;
  }

  char* body_ptr = reinterpret_cast<char*>(out_framed.data() + 4U);
  const size_t body_cap = out_framed.size() - 4U;
  int body_len = 0;

  if (std::strcmp(cmd_type, "QUERY_DEVICE_INFO") == 0) {
    body_len = std::snprintf(
        body_ptr,
        body_cap,
        "{\"commandId\":\"%s\",\"deviceId\":\"%s\",\"status\":\"SUCCESS\","
        "\"swVersion\":\"%s\",\"hwVersion\":\"%s\",\"deviceModel\":\"GLAMP001\"}",
        cmd_id,
        id.device_id,
        id.sw_version,
        id.hw_version);
  } else if (std::strcmp(cmd_type, "QUERY_DEVICE_STATES") == 0) {
    const auto& st = coordinator.state();
    body_len = std::snprintf(
        body_ptr,
        body_cap,
        "{\"commandId\":\"%s\",\"deviceId\":\"%s\",\"status\":\"SUCCESS\","
        "\"states\":{\"on\":%s,\"brightness\":%u,\"color\":{\"temperature\":%u}}}",
        cmd_id,
        id.device_id,
        st.on ? "true" : "false",
        static_cast<unsigned>(st.brightness_pct),
        static_cast<unsigned>(st.color_temp_kelvin));
  } else if (std::strcmp(cmd_type, "EXECUTE") == 0) {
    lighting::StatePatch patch{};
    bool on_v = false;
    uint32_t bri_v = 0U;
    uint32_t temp_v = 0U;
    if (ExtractJsonBoolAfterKey(req_json, "\"on\"", on_v)) {
      patch.has_on = true;
      patch.on = on_v;
    }
    if (ExtractJsonIntAfterKey(req_json, "\"brightness\"", bri_v)) {
      patch.has_brightness = true;
      patch.brightness_pct = static_cast<uint8_t>(std::min<uint32_t>(bri_v, 100U));
    }
    if (ExtractJsonIntAfterKey(req_json, "\"temperature\"", temp_v)) {
      patch.has_kelvin = true;
      patch.color_temp_kelvin = static_cast<uint16_t>(
          std::clamp<uint32_t>(temp_v, lighting::kMinKelvin, lighting::kMaxKelvin));
    }
    const auto& st = coordinator.SetStateFromHost(patch);
    out_state_changed = true;
    body_len = std::snprintf(
        body_ptr,
        body_cap,
        "{\"commandId\":\"%s\",\"deviceId\":\"%s\",\"status\":\"SUCCESS\","
        "\"states\":{\"on\":%s,\"brightness\":%u,\"color\":{\"temperature\":%u}}}",
        cmd_id,
        id.device_id,
        st.on ? "true" : "false",
        static_cast<unsigned>(st.brightness_pct),
        static_cast<unsigned>(st.color_temp_kelvin));
  } else if (std::strcmp(cmd_type, "UPDATE") == 0) {
    if (out_is_update != nullptr) {
      *out_is_update = true;
    }
    body_len = std::snprintf(
        body_ptr,
        body_cap,
        "{\"commandId\":\"%s\",\"deviceId\":\"%s\",\"status\":\"SUCCESS\","
        "\"swVersion\":\"%s\"}",
        cmd_id,
        id.device_id,
        id.sw_version);
  } else {
    return 0U;
  }

  if (body_len <= 0 || static_cast<size_t>(body_len) >= body_cap) {
    return 0U;
  }
  const uint32_t ulen = static_cast<uint32_t>(body_len);
  out_framed[0] = static_cast<uint8_t>((ulen >> 24U) & 0xFFU);
  out_framed[1] = static_cast<uint8_t>((ulen >> 16U) & 0xFFU);
  out_framed[2] = static_cast<uint8_t>((ulen >> 8U) & 0xFFU);
  out_framed[3] = static_cast<uint8_t>(ulen & 0xFFU);
  return 4U + static_cast<size_t>(body_len);
}

size_t BuildGed7MdnsResponse(const GoogleHomeIdentity& id,
                             std::span<uint8_t> out_pkt) noexcept {
  if (id.device_id[0] == '\0' || out_pkt.size() < 256U) {
    return 0U;
  }
  char inst[36]{};
  (void)std::snprintf(inst, sizeof(inst), "GLAMP_%s", id.device_id);

  size_t p = 0U;
  // DNS Header: ID=0, Flags=0x8400 (QR=1, AA=1), QD=0, AN=5, NS=0, AR=0
  if (!WriteBe16(out_pkt, p, 0x0000U) ||
      !WriteBe16(out_pkt, p, 0x8400U) ||
      !WriteBe16(out_pkt, p, 0x0000U) ||
      !WriteBe16(out_pkt, p, 0x0005U) ||
      !WriteBe16(out_pkt, p, 0x0000U) ||
      !WriteBe16(out_pkt, p, 0x0000U)) {
    return 0U;
  }

  // 1) PTR: _ged7._tcp.local. -> GLAMP_<did>._ged7._tcp.local.
  if (!WriteDnsLabels(out_pkt, p, {"_ged7", "_tcp", "local"}) ||
      !WriteBe16(out_pkt, p, 12U) ||      // TYPE PTR
      !WriteBe16(out_pkt, p, 0x0001U) ||  // CLASS IN
      !WriteBe32(out_pkt, p, 120U)) {     // TTL 120s
    return 0U;
  }
  const size_t ptr_rdlen_pos = p;
  if (!WriteBe16(out_pkt, p, 0U)) return 0U;
  const size_t ptr_rdata_start = p;
  if (!WriteDnsLabels(out_pkt, p, {inst, "_ged7", "_tcp", "local"})) return 0U;
  size_t tmp_pos = ptr_rdlen_pos;
  (void)WriteBe16(out_pkt, tmp_pos, static_cast<uint16_t>(p - ptr_rdata_start));

  // 2) SRV: GLAMP_<did>._ged7._tcp.local. -> priority=0 weight=0 port=80 GLAMP_<did>.local.
  if (!WriteDnsLabels(out_pkt, p, {inst, "_ged7", "_tcp", "local"}) ||
      !WriteBe16(out_pkt, p, 33U) ||      // TYPE SRV
      !WriteBe16(out_pkt, p, 0x8001U) ||  // CLASS IN + cache-flush
      !WriteBe32(out_pkt, p, 120U)) {
    return 0U;
  }
  const size_t srv_rdlen_pos = p;
  if (!WriteBe16(out_pkt, p, 0U)) return 0U;
  const size_t srv_rdata_start = p;
  if (!WriteBe16(out_pkt, p, 0U) ||
      !WriteBe16(out_pkt, p, 0U) ||
      !WriteBe16(out_pkt, p, 80U) ||
      !WriteDnsLabels(out_pkt, p, {inst, "local"})) {
    return 0U;
  }
  tmp_pos = srv_rdlen_pos;
  (void)WriteBe16(out_pkt, tmp_pos, static_cast<uint16_t>(p - srv_rdata_start));

  // 3) TXT: GLAMP_<did>._ged7._tcp.local. -> HW=..., MAC=..., FW=..., Model=GLAMP001
  if (!WriteDnsLabels(out_pkt, p, {inst, "_ged7", "_tcp", "local"}) ||
      !WriteBe16(out_pkt, p, 16U) ||      // TYPE TXT
      !WriteBe16(out_pkt, p, 0x8001U) ||  // CLASS IN + cache-flush
      !WriteBe32(out_pkt, p, 120U)) {
    return 0U;
  }
  const size_t txt_rdlen_pos = p;
  if (!WriteBe16(out_pkt, p, 0U)) return 0U;
  const size_t txt_rdata_start = p;
  char kv_hw[20]{};
  char kv_mac[24]{};
  char kv_fw[24]{};
  (void)std::snprintf(kv_hw, sizeof(kv_hw), "HW=%s", id.hw_version);
  (void)std::snprintf(kv_mac, sizeof(kv_mac), "MAC=%s", id.mac_hex12);
  (void)std::snprintf(kv_fw, sizeof(kv_fw), "FW=%s", id.sw_version);
  for (const char* kv : {static_cast<const char*>(kv_hw),
                         static_cast<const char*>(kv_mac),
                         static_cast<const char*>(kv_fw),
                         "Model=GLAMP001"}) {
    const size_t klen = std::strlen(kv);
    if (p + 1U + klen >= out_pkt.size()) return 0U;
    out_pkt[p++] = static_cast<uint8_t>(klen);
    std::memcpy(out_pkt.data() + p, kv, klen);
    p += klen;
  }
  tmp_pos = txt_rdlen_pos;
  (void)WriteBe16(out_pkt, tmp_pos, static_cast<uint16_t>(p - txt_rdata_start));

  // 4) A: GLAMP_<did>.local. -> ipv4[0..3]
  if (!WriteDnsLabels(out_pkt, p, {inst, "local"}) ||
      !WriteBe16(out_pkt, p, 1U) ||       // TYPE A
      !WriteBe16(out_pkt, p, 0x8001U) ||  // CLASS IN + cache-flush
      !WriteBe32(out_pkt, p, 120U) ||
      !WriteBe16(out_pkt, p, 4U)) {
    return 0U;
  }
  if (p + 4U > out_pkt.size()) return 0U;
  std::memcpy(out_pkt.data() + p, id.ipv4, 4U);
  p += 4U;

  // 5) A: dlight.local. -> ipv4[0..3] (friendly browser alias)
  if (!WriteDnsLabels(out_pkt, p, {"dlight", "local"}) ||
      !WriteBe16(out_pkt, p, 1U) ||       // TYPE A
      !WriteBe16(out_pkt, p, 0x8001U) ||  // CLASS IN + cache-flush
      !WriteBe32(out_pkt, p, 120U) ||
      !WriteBe16(out_pkt, p, 4U)) {
    return 0U;
  }
  if (p + 4U > out_pkt.size()) return 0U;
  std::memcpy(out_pkt.data() + p, id.ipv4, 4U);
  p += 4U;

  return p;
}

bool IsGed7MdnsQuery(std::span<const uint8_t> pkt,
                     const GoogleHomeIdentity& id) noexcept {
  // RFC 6762 §6: Reject packets shorter than 12B, response packets (QR=1),
  // or queries with an empty question section (QDCOUNT == 0).
  if (pkt.size() < 12U || (pkt[2] & 0x80U) != 0U ||
      (pkt[4] == 0U && pkt[5] == 0U)) {
    return false;
  }
  if (SpanContainsCaseInsensitive(pkt, "_ged7") ||
      SpanContainsCaseInsensitive(pkt, "_services") ||
      SpanContainsCaseInsensitive(pkt, "\x06" "dlight" "\x05" "local")) {
    return true;
  }
  if (id.device_id[0] != '\0') {
    char inst[36]{};
    (void)std::snprintf(inst, sizeof(inst), "GLAMP_%s", id.device_id);
    if (SpanContainsCaseInsensitive(pkt, inst)) {
      return true;
    }
  }
  return false;
}

const char* TouchGestureName(TouchGesture g) noexcept {
  switch (g) {
    case TouchGesture::kPowerTap:
      return "power_tap";
    case TouchGesture::kSliderUp:
      return "slider_up";
    case TouchGesture::kSliderDown:
      return "slider_down";
    case TouchGesture::kPinholeTap:
      return "pinhole_tap";
    case TouchGesture::kNone:
    default:
      return "none";
  }
}

void TouchGestureTracker::RecordPowerTap() noexcept {
  ++touch_seq_;
  last_gesture_ = TouchGesture::kPowerTap;
}

void TouchGestureTracker::RecordPinholeTap() noexcept {
  ++touch_seq_;
  last_gesture_ = TouchGesture::kPinholeTap;
}

void TouchGestureTracker::RecordBrightnessSlide(uint8_t prev_bri,
                                                uint8_t new_bri) noexcept {
  if (new_bri == prev_bri) {
    return;
  }
  ++touch_seq_;
  if (new_bri <= 20U || (prev_bri > new_bri && (prev_bri - new_bri) >= 12U)) {
    last_gesture_ = TouchGesture::kSliderDown;
  } else {
    last_gesture_ = TouchGesture::kSliderUp;
  }
}

void TouchGestureTracker::RecordKelvinSlide(uint8_t prev_slider,
                                            uint8_t new_slider) noexcept {
  if (new_slider == prev_slider) {
    return;
  }
  ++touch_seq_;
  last_gesture_ =
      (new_slider > prev_slider) ? TouchGesture::kSliderDown : TouchGesture::kSliderUp;
}

void TouchGestureTracker::RecordSimulated(TouchGesture g) noexcept {
  if (g == TouchGesture::kNone) {
    return;
  }
  ++touch_seq_;
  last_gesture_ = g;
}

Wtc401TouchOutput Wtc401TouchDecoder::Step(
    uint32_t dt_ms,
    bool int0_low,
    uint8_t spi0_byte,
    bool int1_low,
    uint8_t spi1_byte,
    const lighting::ComputedState& cur) noexcept {
  Wtc401TouchOutput out{};
  out.on = cur.on;
  out.slider_0_100 = cur.slider_0_100;
  out.brightness_pct = cur.brightness_pct;

  if (power_cooldown_ms_ > 0U) {
    power_cooldown_ms_ =
        (power_cooldown_ms_ > dt_ms) ? (power_cooldown_ms_ - dt_ms) : 0U;
  }

  // Evaluate CS0 power-key press BEFORE any stuck-INT watchdog check so an
  // intentional power tap is never swallowed even if CS1/INT1 is noisy.
  if (int0_low && spi0_byte >= 0x80U && spi0_byte <= 0xBFU) {
    release_clear_ms_ = 0U;
    idle_spi_ms_ = 0U;
    if (!power_key_latched_ && power_cooldown_ms_ == 0U) {
      power_key_latched_ = true;
      power_cooldown_ms_ = 300U;
      int_stuck_ms_ = 0U;
      last_raw0_ = 0xFFU;
      out.has_update = true;
      out.toggle_power = true;
      out.on = !cur.on;
      if (out.on && out.brightness_pct == 0U) {
        out.brightness_pct = 50U;
      }
      return out;
    }
  }

  // Only re-baseline WTC401 if INT0 or INT1 stays asserted continuously for
  // >= 10 seconds (thermal capacitance drift); never tear down SPI on idle.
  if (int0_low || int1_low) {
    int_stuck_ms_ += dt_ms;
    if (int_stuck_ms_ >= 10000U) {
      int_stuck_ms_ = 0U;
      power_key_latched_ = false;
      release_clear_ms_ = 0U;
      idle_spi_ms_ = 0U;
      last_raw0_ = 0xFFU;
      last_raw1_ = 0xFFU;
      out.needs_reinit = true;
      return out;
    }
  } else {
    int_stuck_ms_ = 0U;
  }

  if (int0_low) {
    release_clear_ms_ = 0U;
    if (spi0_byte >= 0x80U && spi0_byte <= 0xBFU) {
      idle_spi_ms_ = 0U;
    } else if (spi0_byte >= 1U && spi0_byte <= 63U) {
      idle_spi_ms_ = 0U;
      if (!power_key_latched_ && power_cooldown_ms_ == 0U && cur.on) {
        const int diff = (last_raw0_ == 0xFFU)
                             ? 100
                             : ((spi0_byte >= last_raw0_)
                                    ? static_cast<int>(spi0_byte - last_raw0_)
                                    : static_cast<int>(last_raw0_ - spi0_byte));
        if (diff >= 2) {
          int_stuck_ms_ = 0U;
          last_raw0_ = spi0_byte;
          const uint32_t clamped = std::min<uint32_t>(spi0_byte, 52U);
          const uint8_t bri = static_cast<uint8_t>(std::clamp<uint32_t>(
              ((clamped - 1U) * 99U) / 51U + 1U, 1U, 100U));
          if (bri != cur.brightness_pct) {
            out.has_update = true;
            out.brightness_slid = true;
            out.on = true;
            out.brightness_pct = bri;
          }
        }
      }
    } else {
      idle_spi_ms_ += dt_ms;
      if (idle_spi_ms_ >= 75U) {
        power_key_latched_ = false;
        last_raw0_ = 0xFFU;
      }
    }
  } else {
    idle_spi_ms_ = 0U;
    release_clear_ms_ += dt_ms;
    if (release_clear_ms_ >= 50U) {
      power_key_latched_ = false;
      last_raw0_ = 0xFFU;
    }
  }

  if (int1_low) {
    if (spi1_byte >= 1U && spi1_byte <= 63U && !power_key_latched_ &&
        power_cooldown_ms_ == 0U && out.on) {
      const int diff = (last_raw1_ == 0xFFU)
                           ? 100
                           : ((spi1_byte >= last_raw1_)
                                  ? static_cast<int>(spi1_byte - last_raw1_)
                                  : static_cast<int>(last_raw1_ - spi1_byte));
      if (diff >= 2) {
        int_stuck_ms_ = 0U;
        last_raw1_ = spi1_byte;
        const uint32_t clamped = std::min<uint32_t>(spi1_byte, 52U);
        const uint8_t slider =
            static_cast<uint8_t>(((clamped - 1U) * 100U) / 51U);
        if (slider != out.slider_0_100) {
          out.has_update = true;
          out.slider_0_100 = slider;
        }
      }
    }
  } else {
    last_raw1_ = 0xFFU;
  }

  return out;
}

void PresenceAutoWakeEngine::NotifyManualPowerOff() noexcept {
  if (present_) {
    suppressed_until_departure_ = true;
  }
}

PresenceAction PresenceAutoWakeEngine::ObserveSignal(
    uint64_t now_ms,
    int8_t rssi_dbm,
    bool lamp_currently_on) noexcept {
  if (!cfg_.enabled || rssi_dbm < cfg_.rssi_threshold_dbm) {
    return PresenceAction::kNone;
  }
  last_rssi_dbm_ = rssi_dbm;
  last_seen_ms_ = now_ms;
  const bool was_present = present_;
  present_ = true;
  if (!was_present && !suppressed_until_departure_ && !lamp_currently_on) {
    return PresenceAction::kWakeSunrise;
  }
  return PresenceAction::kNone;
}

PresenceAction PresenceAutoWakeEngine::PollIdle(
    uint64_t now_ms, bool lamp_currently_on) noexcept {
  if (!cfg_.enabled || !present_) {
    return PresenceAction::kNone;
  }
  if (now_ms >= last_seen_ms_ &&
      (now_ms - last_seen_ms_) >= static_cast<uint64_t>(cfg_.auto_off_timeout_ms)) {
    present_ = false;
    suppressed_until_departure_ = false;
    if (lamp_currently_on) {
      return PresenceAction::kAutoPowerOff;
    }
  }
  return PresenceAction::kNone;
}

}  // namespace open_dlight::rpc

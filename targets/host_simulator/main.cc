// Copyright 2026 The open-dlight Authors
// SPDX-License-Identifier: Apache-2.0
//
// Host simulator binary running the full C++20 DLightCoordinator + Megawin
// loopback on macOS/Linux without physical ESP32 hardware.

#include <array>
#include <cstdio>
#include <span>

#include "modules/rpc_service/rpc_service.h"

namespace {

class LoopbackSink final : public open_dlight::rpc::MegawinTxSink {
 public:
  bool SendMegawinFrame(std::span<const uint8_t> frame) noexcept override {
    last_len = frame.size();
    std::printf("[sim->megawin] TX (%zuB):", frame.size());
    for (const uint8_t b : frame) {
      std::printf(" %02x", b);
    }
    std::printf("\n");
    return true;
  }
  size_t last_len = 0;
};

}  // namespace

int main() {
  LoopbackSink sink;
  open_dlight::rpc::DLightCoordinator coord(&sink);

  open_dlight::lighting::StatePatch patch{};
  patch.has_on = true;
  patch.on = true;
  patch.has_brightness = true;
  patch.brightness_pct = 75;
  patch.has_kelvin = true;
  patch.color_temp_kelvin = 4000;

  const auto& st = coord.SetStateFromHost(patch);
  std::printf(
      "[host_simulator] on=%d bright=%u%% kelvin=%uK warm_pwm=%u cool_pwm=%u\n",
      st.on ? 1 : 0, st.brightness_pct, st.color_temp_kelvin,
      st.warm_pwm_permille, st.cool_pwm_permille);
  return sink.last_len == 12U ? 0 : 1;
}

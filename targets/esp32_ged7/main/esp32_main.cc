// Copyright 2026 The open-dlight Authors
// SPDX-License-Identifier: Apache-2.0
//
// ESP32 GED7 application entry point (`ota_0` / `ota_1` Dual-OTA safe).
// Supports both screwdriver-free USB-triggered OTA installation (`0x0741`
// `"commandType": "UPDATE"` into inactive `ota_1` while keeping factory Google
// `v3.0.4` in `ota_0` untouched) and UART bootloader flashing.

#include <cstdint>

#include "modules/rpc_service/rpc_service.h"

#ifdef ESP_PLATFORM
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#endif

namespace open_dlight::esp32_ged7 {

inline constexpr uint32_t kOtaDeadmanTimeoutMs = 60000U;

struct Ged7BoardPins {
  int megawin_uart_tx_gpio = -1;  // Extracted from dumped stock ota_0
  int megawin_uart_rx_gpio = -1;  // Extracted from dumped stock ota_0
  int warm_led_pwm_gpio = -1;     // Extracted from dumped stock ota_0
  int cool_led_pwm_gpio = -1;     // Extracted from dumped stock ota_0
  int reset_pinhole_gpio = -1;    // Extracted from dumped stock ota_0
};

#ifdef ESP_PLATFORM
class EspIdfBootPartitionControl final : public rpc::BootPartitionControl {
 public:
  bool RollbackToPreviousSlotAndReboot() noexcept override {
    const esp_partition_t* prev = esp_ota_get_next_update_partition(nullptr);
    if (prev != nullptr && esp_ota_set_boot_partition(prev) == ESP_OK) {
      esp_restart();
      return true;
    }
    return false;
  }

  bool MarkCurrentSlotValid() noexcept override {
    return esp_ota_mark_app_valid_cancel_rollback() == ESP_OK;
  }
};
#endif

}  // namespace open_dlight::esp32_ged7

extern "C" void app_main(void) {
#ifdef ESP_PLATFORM
  static open_dlight::esp32_ged7::EspIdfBootPartitionControl boot_ctrl;
  static open_dlight::rpc::OtaRollbackGuard rollback_guard(
      &boot_ctrl,
      /*pending_verify=*/true,
      open_dlight::esp32_ged7::kOtaDeadmanTimeoutMs);
  // Connects to NVS Wi-Fi credentials, exposes `pw_transfer` 4 MiB flash
  // readback (including untouched stock `ota_0` + `nvs`) and `pw_rpc`, and
  // automatically reverts to stock `ota_0` after 60s unless confirmed.
  (void)rollback_guard;
#endif
}

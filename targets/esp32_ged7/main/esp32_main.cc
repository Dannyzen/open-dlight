// Copyright 2026 The open-dlight Authors
// SPDX-License-Identifier: Apache-2.0
//
// ESP32 GED7 application entry point.
// Pin assignments below (`kPinMegawinUartTx`, `kPinMegawinUartRx`, `kPinWarmPwm`,
// `kPinCoolPwm`) are populated from `open-dlight analyze-dump` in Beads task
// dl-b2c.2 once the 4 MiB stock backup is captured.

#include "modules/rpc_service/rpc_service.h"

namespace open_dlight::esp32_ged7 {

struct Ged7BoardPins {
  int megawin_uart_tx_gpio = -1;  // Determined in dl-b2c.2
  int megawin_uart_rx_gpio = -1;  // Determined in dl-b2c.2
  int warm_led_pwm_gpio = -1;     // Determined in dl-b2c.2
  int cool_led_pwm_gpio = -1;     // Determined in dl-b2c.2
  int reset_pinhole_gpio = -1;    // Determined in dl-b2c.2
};

}  // namespace open_dlight::esp32_ged7

extern "C" void app_main(void) {
  // Initialized with FreeRTOS tasks driving pw_hdlc/pw_rpc over UART, BLE GATT,
  // and TCP :3333 / mDNS once Ged7BoardPins are verified in dl-b2c.2.
}

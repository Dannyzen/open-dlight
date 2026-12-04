// Copyright 2026 The open-dlight Authors
// SPDX-License-Identifier: Apache-2.0
//
// Standalone Pigweed Firmware for Google dLight (`Model GED7` / `GLAMP001`).
// - Dual-OTA (`ota_0` / `ota_1`) safe: preserves stock `nvs` & `factory_nvs`
//   100% read-only (`WIFI_STORAGE_RAM`) and runs `OtaRollbackGuard` (60s
//   self-reverting deadman timer until confirmed, plus physical 3s GPIO 13
//   pinhole rollback escape hatch).
// - Drives GED7 hardware peripherals directly on physical ESP32:
//   * 20 kHz 10-bit High-Speed LEDC PWM (`GPIO 32` 6000K Cool, `GPIO 33` 2600K
//     Warm, `GPIO 15` active-low driver gate, 14W `<=1050` permille thermal cap)
//   * Bidirectional `0x55AA` Megawin MG84FL54BD USB HID bridge on `UART_NUM_1`
//     (`115200` 8N1, `TX = GPIO 18`, `RX = GPIO 5`)
//   * Dual Wincom `WTC401` SPI capacitive touch sliders + power key (`SPI2_HOST`
//     Mode 3 @ 1 MHz, `MOSI=27, MISO=14, SCLK=12, CS0=26, CS1=25, INT=34/35`)
// - Serves agentic HTTP JSON control & backup endpoints on `:3380`:
//   * `GET /api/info`, `GET /api/state`, `POST /api/state` (steady + waveforms!)
//   * `GET /api/flash.bin`, `POST /api/confirm`, `POST /api/rollback`

#include <cstdint>

#include "modules/rpc_service/rpc_service.h"

#ifdef ESP_PLATFORM
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/spi_master.h"
#include "driver/uart.h"
#include "esp_event.h"
#include "esp_flash.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#ifdef CONFIG_ETH_USE_OPENETH
#include "esp_eth.h"
#endif
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#endif

namespace open_dlight::esp32_ged7 {

inline constexpr uint32_t kOtaDeadmanTimeoutMs = 60000U;
inline constexpr uint16_t kHttpControlPort = 3380U;
inline constexpr uint32_t kExpectedFlashBytes = 4U * 1024U * 1024U;
inline constexpr uint32_t kFxTickPeriodMs = 20U;  // 50 Hz hardware PWM / FX tick

// Hardware pinout verified directly from stock `Google_Lamp` (`v3.0.4`, `app_hal.c` /
// `hsw_touch_wtc401.c` / `hsw_touch_tk18`) via `ota_1` 4 MiB SPI flash readback.
struct Ged7BoardPins {
  int megawin_uart_num = 1;
  int megawin_uart_baud = 115200;
  int megawin_uart_tx_gpio = 18;
  int megawin_uart_rx_gpio = 5;

  int led_cool_pwm_gpio = 32;  // LEDC_CHANNEL_0 (6000K Cool White)
  int led_warm_pwm_gpio = 33;  // LEDC_CHANNEL_1 (2600K Warm White)
  int led_driver_gate_gpio = 15;
  uint32_t led_pwm_freq_hz = 20000U;

  int pinhole_reset_btn_gpio = 13;  // Active-low (3000ms Rollback to ota_0)
  int status_led_inv_gpio = 23;
  int status_led_gpio = 2;

  int hw_rev_bit3_gpio = 4;
  int hw_rev_bit2_gpio = 19;
  int hw_rev_bit1_gpio = 21;
  int hw_rev_bit0_gpio = 22;

  int touch_spi_mosi_or_i2c_scl_gpio = 27;
  int touch_spi_miso_or_i2c_sda_gpio = 14;
  int touch_spi_sclk_gpio = 12;
  int touch_wtc0_cs_gpio = 26;
  int touch_wtc1_cs_or_tk18_int_gpio = 25;
  int touch_wtc0_int_gpio = 34;
  int touch_wtc1_int_gpio = 35;
};

#ifdef ESP_PLATFORM
namespace {

constexpr const char* kLogTag = "open_dlight";
constexpr Ged7BoardPins kPins{};

StaticSemaphore_t g_coord_mutex_buf{};
SemaphoreHandle_t g_coord_mutex = nullptr;
const char* g_hw_rev_str = "qemu";

class EspMegawinUartSink final : public rpc::MegawinTxSink {
 public:
  bool SendMegawinFrame(std::span<const uint8_t> frame) noexcept override {
#ifndef CONFIG_ETH_USE_OPENETH
    if (!initialized_ || frame.empty()) {
      return true;
    }
    const int written = uart_write_bytes(
        static_cast<uart_port_t>(kPins.megawin_uart_num),
        reinterpret_cast<const char*>(frame.data()),
        frame.size());
    return written == static_cast<int>(frame.size());
#else
    (void)frame;
    return true;
#endif
  }

  void set_initialized(bool ready) noexcept { initialized_ = ready; }

 private:
  bool initialized_ = false;
};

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

class EspSystemControl final : public rpc::SystemControl {
 public:
  void RebootDevice() noexcept override {
    vTaskDelay(pdMS_TO_TICKS(50));
    esp_restart();
  }
};

EspMegawinUartSink g_uart_sink;
EspSystemControl g_sys_ctrl;
rpc::DLightCoordinator g_coordinator(&g_uart_sink, &g_sys_ctrl);
EspIdfBootPartitionControl g_boot_ctrl;
rpc::OtaRollbackGuard g_rollback_guard(&g_boot_ctrl,
                                       /*pending_verify=*/true,
                                       kOtaDeadmanTimeoutMs);
volatile int64_t g_last_activity_us = 0;

void TouchOtaActivity() { g_last_activity_us = esp_timer_get_time(); }

const char* WaveformName(lighting::WaveformKind kind) noexcept {
  switch (kind) {
    case lighting::WaveformKind::kBreathe:
      return "breathe";
    case lighting::WaveformKind::kDoublePulse:
      return "double_pulse";
    case lighting::WaveformKind::kCandle:
      return "candle";
    case lighting::WaveformKind::kPomodoroWarmdown:
      return "pomodoro_warmdown";
    case lighting::WaveformKind::kSunrise:
      return "sunrise";
    case lighting::WaveformKind::kNone:
    default:
      return "none";
  }
}

lighting::WaveformKind ParseWaveformName(const char* s) noexcept {
  if (std::strstr(s, "\"breathe\"") != nullptr) {
    return lighting::WaveformKind::kBreathe;
  }
  if (std::strstr(s, "\"double_pulse\"") != nullptr) {
    return lighting::WaveformKind::kDoublePulse;
  }
  if (std::strstr(s, "\"candle\"") != nullptr) {
    return lighting::WaveformKind::kCandle;
  }
  if (std::strstr(s, "\"pomodoro_warmdown\"") != nullptr) {
    return lighting::WaveformKind::kPomodoroWarmdown;
  }
  if (std::strstr(s, "\"sunrise\"") != nullptr) {
    return lighting::WaveformKind::kSunrise;
  }
  return lighting::WaveformKind::kNone;
}

bool ParseJsonIntField(const char* body, const char* key, uint32_t& out) noexcept {
  const char* pos = std::strstr(body, key);
  if (pos == nullptr) {
    return false;
  }
  pos += std::strlen(key);
  while (*pos == ' ' || *pos == ':' || *pos == '\t') {
    ++pos;
  }
  if (*pos < '0' || *pos > '9') {
    return false;
  }
  out = static_cast<uint32_t>(std::strtoul(pos, nullptr, 10));
  return true;
}

bool ParseJsonBoolField(const char* body, const char* key, bool& out) noexcept {
  const char* pos = std::strstr(body, key);
  if (pos == nullptr) {
    return false;
  }
  pos += std::strlen(key);
  while (*pos == ' ' || *pos == ':' || *pos == '\t') {
    ++pos;
  }
  if (std::strncmp(pos, "true", 4) == 0) {
    out = true;
    return true;
  }
  if (std::strncmp(pos, "false", 5) == 0) {
    out = false;
    return true;
  }
  return false;
}

void ApplyHardwareLedc(const lighting::ComputedState& st) noexcept {
#ifndef CONFIG_ETH_USE_OPENETH
  (void)ledc_set_duty(LEDC_HIGH_SPEED_MODE, LEDC_CHANNEL_0, st.ledc_cool_10bit);
  (void)ledc_update_duty(LEDC_HIGH_SPEED_MODE, LEDC_CHANNEL_0);
  (void)ledc_set_duty(LEDC_HIGH_SPEED_MODE, LEDC_CHANNEL_1, st.ledc_warm_10bit);
  (void)ledc_update_duty(LEDC_HIGH_SPEED_MODE, LEDC_CHANNEL_1);

  const bool gate_active = (st.ledc_cool_10bit > 0U || st.ledc_warm_10bit > 0U);
  (void)gpio_set_level(
      static_cast<gpio_num_t>(kPins.led_driver_gate_gpio), gate_active ? 0 : 1);
  (void)gpio_set_level(
      static_cast<gpio_num_t>(kPins.status_led_gpio), st.on ? 1 : 0);
  (void)gpio_set_level(
      static_cast<gpio_num_t>(kPins.status_led_inv_gpio), st.on ? 0 : 1);
#else
  (void)st;
#endif
}

#ifndef CONFIG_ETH_USE_OPENETH
void InitGed7LedcAndGpios() {
  gpio_config_t out_cfg{};
  out_cfg.pin_bit_mask = (1ULL << kPins.led_driver_gate_gpio) |
                         (1ULL << kPins.status_led_gpio) |
                         (1ULL << kPins.status_led_inv_gpio);
  out_cfg.mode = GPIO_MODE_OUTPUT;
  (void)gpio_config(&out_cfg);
  // Keep 14W LED driver gate disabled (active-low -> 1) until duty > 0.
  (void)gpio_set_level(static_cast<gpio_num_t>(kPins.led_driver_gate_gpio), 1);
  (void)gpio_set_level(static_cast<gpio_num_t>(kPins.status_led_gpio), 0);
  (void)gpio_set_level(static_cast<gpio_num_t>(kPins.status_led_inv_gpio), 1);

  gpio_config_t in_cfg{};
  in_cfg.pin_bit_mask = (1ULL << kPins.pinhole_reset_btn_gpio) |
                        (1ULL << kPins.hw_rev_bit3_gpio) |
                        (1ULL << kPins.hw_rev_bit2_gpio) |
                        (1ULL << kPins.hw_rev_bit1_gpio) |
                        (1ULL << kPins.hw_rev_bit0_gpio);
  in_cfg.mode = GPIO_MODE_INPUT;
  in_cfg.pull_up_en = GPIO_PULLUP_ENABLE;
  (void)gpio_config(&in_cfg);

  const int rev_code =
      (gpio_get_level(static_cast<gpio_num_t>(kPins.hw_rev_bit3_gpio)) << 3) |
      (gpio_get_level(static_cast<gpio_num_t>(kPins.hw_rev_bit2_gpio)) << 2) |
      (gpio_get_level(static_cast<gpio_num_t>(kPins.hw_rev_bit1_gpio)) << 1) |
      gpio_get_level(static_cast<gpio_num_t>(kPins.hw_rev_bit0_gpio));
  g_hw_rev_str = (rev_code == 3) ? "1.3" : "1.2";

  ledc_timer_config_t tcfg{};
  tcfg.speed_mode = LEDC_HIGH_SPEED_MODE;
  tcfg.duty_resolution = LEDC_TIMER_10_BIT;
  tcfg.timer_num = LEDC_TIMER_0;
  tcfg.freq_hz = kPins.led_pwm_freq_hz;
  tcfg.clk_cfg = LEDC_AUTO_CLK;
  (void)ledc_timer_config(&tcfg);

  ledc_channel_config_t cool_ch{};
  cool_ch.gpio_num = kPins.led_cool_pwm_gpio;
  cool_ch.speed_mode = LEDC_HIGH_SPEED_MODE;
  cool_ch.channel = LEDC_CHANNEL_0;
  cool_ch.timer_sel = LEDC_TIMER_0;
  cool_ch.duty = 0;
  (void)ledc_channel_config(&cool_ch);

  ledc_channel_config_t warm_ch{};
  warm_ch.gpio_num = kPins.led_warm_pwm_gpio;
  warm_ch.speed_mode = LEDC_HIGH_SPEED_MODE;
  warm_ch.channel = LEDC_CHANNEL_1;
  warm_ch.timer_sel = LEDC_TIMER_0;
  warm_ch.duty = 0;
  (void)ledc_channel_config(&warm_ch);
}

void InitMegawinUartBridge() {
  uart_config_t ucfg{};
  ucfg.baud_rate = kPins.megawin_uart_baud;
  ucfg.data_bits = UART_DATA_8_BITS;
  ucfg.parity = UART_PARITY_DISABLE;
  ucfg.stop_bits = UART_STOP_BITS_1;
  ucfg.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
  ucfg.source_clk = UART_SCLK_DEFAULT;

  const auto port = static_cast<uart_port_t>(kPins.megawin_uart_num);
  if (uart_driver_install(port, 1024, 1024, 0, nullptr, 0) == ESP_OK) {
    (void)uart_param_config(port, &ucfg);
    (void)uart_set_pin(port,
                       kPins.megawin_uart_tx_gpio,
                       kPins.megawin_uart_rx_gpio,
                       UART_PIN_NO_CHANGE,
                       UART_PIN_NO_CHANGE);
    g_uart_sink.set_initialized(true);
  }
}

void MegawinUartRxTask(void* /*arg*/) {
  uint8_t rx_buf[128]{};
  const auto port = static_cast<uart_port_t>(kPins.megawin_uart_num);
  while (true) {
    const int n = uart_read_bytes(port, rx_buf, sizeof(rx_buf), pdMS_TO_TICKS(25));
    if (n > 0) {
      TouchOtaActivity();
      if (xSemaphoreTake(g_coord_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        if (g_coordinator.OnMegawinRxBytes(
                std::span<const uint8_t>(rx_buf, static_cast<size_t>(n)))) {
          ApplyHardwareLedc(g_coordinator.state());
        }
        (void)xSemaphoreGive(g_coord_mutex);
      }
    }
  }
}

uint8_t Wtc401TransferByte(spi_device_handle_t spi,
                           int cs_gpio,
                           uint8_t tx_byte) {
  uint8_t rx_byte = 0xFFU;
  spi_transaction_t t{};
  t.length = 8;
  t.tx_buffer = &tx_byte;
  t.rx_buffer = &rx_byte;
  (void)gpio_set_level(static_cast<gpio_num_t>(cs_gpio), 0);
  (void)spi_device_polling_transmit(spi, &t);
  (void)gpio_set_level(static_cast<gpio_num_t>(cs_gpio), 1);
  return rx_byte;
}

void TouchAndPinholeTask(void* /*arg*/) {
  spi_device_handle_t wtc_spi = nullptr;
  const bool use_wtc401 = (std::strcmp(g_hw_rev_str, "1.2") == 0);
  if (use_wtc401) {
    gpio_config_t cs_cfg{};
    cs_cfg.pin_bit_mask = (1ULL << kPins.touch_wtc0_cs_gpio) |
                          (1ULL << kPins.touch_wtc1_cs_or_tk18_int_gpio);
    cs_cfg.mode = GPIO_MODE_OUTPUT;
    (void)gpio_config(&cs_cfg);
    (void)gpio_set_level(static_cast<gpio_num_t>(kPins.touch_wtc0_cs_gpio), 1);
    (void)gpio_set_level(
        static_cast<gpio_num_t>(kPins.touch_wtc1_cs_or_tk18_int_gpio), 1);

    gpio_config_t int_cfg{};
    int_cfg.pin_bit_mask =
        (1ULL << kPins.touch_wtc0_int_gpio) | (1ULL << kPins.touch_wtc1_int_gpio);
    int_cfg.mode = GPIO_MODE_INPUT;
    (void)gpio_config(&int_cfg);

    spi_bus_config_t buscfg{};
    buscfg.mosi_io_num = kPins.touch_spi_mosi_or_i2c_scl_gpio;
    buscfg.miso_io_num = kPins.touch_spi_miso_or_i2c_sda_gpio;
    buscfg.sclk_io_num = kPins.touch_spi_sclk_gpio;
    buscfg.quadwp_io_num = -1;
    buscfg.quadhd_io_num = -1;
    if (spi_bus_initialize(SPI2_HOST, &buscfg, SPI_DMA_DISABLED) == ESP_OK) {
      spi_device_interface_config_t devcfg{};
      devcfg.clock_speed_hz = 1000000;
      devcfg.mode = 3;
      devcfg.spics_io_num = -1;
      devcfg.queue_size = 1;
      if (spi_bus_add_device(SPI2_HOST, &devcfg, &wtc_spi) == ESP_OK) {
        (void)Wtc401TransferByte(wtc_spi, kPins.touch_wtc0_cs_gpio, 0xFFU);
        (void)Wtc401TransferByte(
            wtc_spi, kPins.touch_wtc1_cs_or_tk18_int_gpio, 0xFFU);
        // Factory sensitivity = 11 (`0x0B` on ch0, `0x2B` on ch1)
        (void)Wtc401TransferByte(wtc_spi, kPins.touch_wtc0_cs_gpio, 0x0BU);
        (void)Wtc401TransferByte(
            wtc_spi, kPins.touch_wtc1_cs_or_tk18_int_gpio, 0x2BU);
      }
    }
  }

  uint32_t pinhole_held_ms = 0U;
  bool power_key_down = false;
  while (true) {
    vTaskDelay(pdMS_TO_TICKS(25));

    // Hardware safety escape hatch: 3s hold on GPIO 13 pinhole rolls back to ota_0!
    if (gpio_get_level(static_cast<gpio_num_t>(kPins.pinhole_reset_btn_gpio)) == 0) {
      pinhole_held_ms += 25U;
      if (pinhole_held_ms >= 3000U) {
        ESP_LOGW(kLogTag, "Pinhole held 3s -> rolling back to stock ota_0!");
        (void)g_boot_ctrl.RollbackToPreviousSlotAndReboot();
      }
    } else {
      pinhole_held_ms = 0U;
    }

    if (wtc_spi == nullptr) {
      continue;
    }
    if (gpio_get_level(static_cast<gpio_num_t>(kPins.touch_wtc0_int_gpio)) == 0) {
      const uint8_t d0 =
          Wtc401TransferByte(wtc_spi, kPins.touch_wtc0_cs_gpio, 0xFFU);
      if (d0 >= 0x80U && d0 <= 0x86U) {
        power_key_down = true;
      } else if (d0 == 0xFFU && power_key_down) {
        power_key_down = false;
        TouchOtaActivity();
        if (xSemaphoreTake(g_coord_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
          const auto cur = g_coordinator.state();
          const auto& st = g_coordinator.NotifyLocalTouchState(
              !cur.on, cur.slider_0_100, cur.brightness_pct);
          ApplyHardwareLedc(st);
          (void)xSemaphoreGive(g_coord_mutex);
        }
      } else if (d0 <= 52U) {
        const uint8_t bri = static_cast<uint8_t>(
            std::clamp<uint32_t>((static_cast<uint32_t>(d0) * 100U) / 52U, 1U, 100U));
        TouchOtaActivity();
        if (xSemaphoreTake(g_coord_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
          const auto cur = g_coordinator.state();
          const auto& st =
              g_coordinator.NotifyLocalTouchState(/*on=*/true, cur.slider_0_100, bri);
          ApplyHardwareLedc(st);
          (void)xSemaphoreGive(g_coord_mutex);
        }
      }
    }
    if (gpio_get_level(static_cast<gpio_num_t>(kPins.touch_wtc1_int_gpio)) == 0) {
      const uint8_t d1 = Wtc401TransferByte(
          wtc_spi, kPins.touch_wtc1_cs_or_tk18_int_gpio, 0xFFU);
      if (d1 <= 52U) {
        const uint8_t slider = static_cast<uint8_t>(
            std::min<uint32_t>((static_cast<uint32_t>(d1) * 100U) / 52U, 100U));
        TouchOtaActivity();
        if (xSemaphoreTake(g_coord_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
          const auto cur = g_coordinator.state();
          const auto& st =
              g_coordinator.NotifyLocalTouchState(cur.on, slider, cur.brightness_pct);
          ApplyHardwareLedc(st);
          (void)xSemaphoreGive(g_coord_mutex);
        }
      }
    }
  }
}
#endif

void PwmAndFxTickTask(void* /*arg*/) {
  while (true) {
    vTaskDelay(pdMS_TO_TICKS(kFxTickPeriodMs));
    if (xSemaphoreTake(g_coord_mutex, pdMS_TO_TICKS(15)) == pdTRUE) {
      if (g_coordinator.state().active_waveform !=
          lighting::WaveformKind::kNone) {
        const auto& st = g_coordinator.Tick(kFxTickPeriodMs);
        ApplyHardwareLedc(st);
      }
      (void)xSemaphoreGive(g_coord_mutex);
    }
  }
}

void DeadmanRollbackTask(void* /*arg*/) {
  TouchOtaActivity();
  while (true) {
    vTaskDelay(pdMS_TO_TICKS(1000));
    const int64_t idle_us = esp_timer_get_time() - g_last_activity_us;
    const uint32_t idle_ms =
        idle_us > 0 ? static_cast<uint32_t>(idle_us / 1000LL) : 0U;
    (void)g_rollback_guard.PollElapsed(idle_ms);
  }
}

#ifndef CONFIG_ETH_USE_OPENETH
void WifiEventHandler(void* /*arg*/,
                      esp_event_base_t event_base,
                      int32_t event_id,
                      void* /*event_data*/) {
  if (event_base == WIFI_EVENT &&
      (event_id == WIFI_EVENT_STA_START ||
       event_id == WIFI_EVENT_STA_DISCONNECTED)) {
    (void)esp_wifi_connect();
  }
}
#endif

int FormatStateJson(char* buf,
                    size_t cap,
                    const lighting::ComputedState& st) noexcept {
  return std::snprintf(
      buf,
      cap,
      "{\"on\":%s,\"brightness_pct\":%u,\"color_temp_kelvin\":%u,"
      "\"slider_0_100\":%u,\"warm_pwm_permille\":%u,\"cool_pwm_permille\":%u,"
      "\"ledc_warm_10bit\":%u,\"ledc_cool_10bit\":%u,\"waveform\":\"%s\"}",
      st.on ? "true" : "false",
      static_cast<unsigned>(st.brightness_pct),
      static_cast<unsigned>(st.color_temp_kelvin),
      static_cast<unsigned>(st.slider_0_100),
      static_cast<unsigned>(st.warm_pwm_permille),
      static_cast<unsigned>(st.cool_pwm_permille),
      static_cast<unsigned>(st.ledc_warm_10bit),
      static_cast<unsigned>(st.ledc_cool_10bit),
      WaveformName(st.active_waveform));
}

esp_err_t HandleGetInfo(httpd_req_t* req) {
  TouchOtaActivity();
  uint8_t mac[6]{};
  (void)esp_read_mac(mac, ESP_MAC_WIFI_STA);
  const esp_partition_t* running = esp_ota_get_running_partition();
  const esp_partition_t* next = esp_ota_get_next_update_partition(nullptr);
  uint32_t flash_size = 0;
  (void)esp_flash_get_size(nullptr, &flash_size);

  lighting::ComputedState st{};
  if (xSemaphoreTake(g_coord_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
    st = g_coordinator.state();
    (void)xSemaphoreGive(g_coord_mutex);
  }

  char json[640]{};
  const int len = std::snprintf(
      json,
      sizeof(json),
      "{\"project\":\"open_dlight\",\"version\":\"0.2.0\",\"hw_rev\":\"%s\","
      "\"mac_address\":\"%02X:%02X:%02X:%02X:%02X:%02X\","
      "\"running_partition\":\"%s\",\"next_partition\":\"%s\","
      "\"flash_size_bytes\":%lu,\"pending_verify\":%s,\"on\":%s,"
      "\"brightness_pct\":%u,\"color_temp_kelvin\":%u,"
      "\"warm_pwm_permille\":%u,\"cool_pwm_permille\":%u,\"waveform\":\"%s\"}",
      g_hw_rev_str,
      mac[0],
      mac[1],
      mac[2],
      mac[3],
      mac[4],
      mac[5],
      running != nullptr ? running->label : "unknown",
      next != nullptr ? next->label : "unknown",
      static_cast<unsigned long>(flash_size),
      g_rollback_guard.is_pending_verify() ? "true" : "false",
      st.on ? "true" : "false",
      static_cast<unsigned>(st.brightness_pct),
      static_cast<unsigned>(st.color_temp_kelvin),
      static_cast<unsigned>(st.warm_pwm_permille),
      static_cast<unsigned>(st.cool_pwm_permille),
      WaveformName(st.active_waveform));

  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, json, len);
}

esp_err_t HandleGetState(httpd_req_t* req) {
  TouchOtaActivity();
  lighting::ComputedState st{};
  if (xSemaphoreTake(g_coord_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
    st = g_coordinator.state();
    (void)xSemaphoreGive(g_coord_mutex);
  }
  char json[320]{};
  const int len = FormatStateJson(json, sizeof(json), st);
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, json, len);
}

esp_err_t HandlePostState(httpd_req_t* req) {
  TouchOtaActivity();
  char body[384]{};
  const int total = req->content_len;
  if (total <= 0 || total >= static_cast<int>(sizeof(body))) {
    return httpd_resp_send_err(
        req, HTTPD_400_BAD_REQUEST, "Invalid JSON body length");
  }
  int received = 0;
  while (received < total) {
    const int r = httpd_req_recv(req, body + received, total - received);
    if (r <= 0) {
      return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Incomplete body");
    }
    received += r;
  }
  body[received] = '\0';

  lighting::ComputedState updated{};
  if (xSemaphoreTake(g_coord_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
    if (std::strstr(body, "\"waveform\"") != nullptr &&
        std::strstr(body, "\"none\"") == nullptr) {
      const auto wf_kind = ParseWaveformName(body);
      uint32_t k = g_coordinator.state().color_temp_kelvin;
      uint32_t bri = 85U;
      uint32_t period_ms = 1200U;
      uint32_t cycles = 0U;
      (void)ParseJsonIntField(body, "\"color_temp_kelvin\"", k);
      (void)ParseJsonIntField(body, "\"brightness_pct\"", bri);
      (void)ParseJsonIntField(body, "\"period_ms\"", period_ms);
      (void)ParseJsonIntField(body, "\"cycles\"", cycles);
      updated = g_coordinator.StartWaveformFromHost(
          wf_kind,
          static_cast<uint16_t>(k),
          static_cast<uint8_t>(std::min<uint32_t>(bri, 100U)),
          period_ms,
          static_cast<uint16_t>(std::min<uint32_t>(cycles, 1000U)));
    } else {
      lighting::StatePatch patch{};
      bool on_val = false;
      uint32_t bri_val = 0U;
      uint32_t k_val = 0U;
      if (ParseJsonBoolField(body, "\"on\"", on_val)) {
        patch.has_on = true;
        patch.on = on_val;
      }
      if (ParseJsonIntField(body, "\"brightness_pct\"", bri_val)) {
        patch.has_brightness = true;
        patch.brightness_pct =
            static_cast<uint8_t>(std::min<uint32_t>(bri_val, 100U));
      }
      if (ParseJsonIntField(body, "\"color_temp_kelvin\"", k_val)) {
        patch.has_kelvin = true;
        patch.color_temp_kelvin = static_cast<uint16_t>(k_val);
      }
      updated = g_coordinator.SetStateFromHost(patch);
    }
    ApplyHardwareLedc(updated);
    (void)xSemaphoreGive(g_coord_mutex);
  }

  char json[320]{};
  const int len = FormatStateJson(json, sizeof(json), updated);
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, json, len);
}

esp_err_t HandleGetFlashBin(httpd_req_t* req) {
  static uint8_t s_chunk[8192]{};
  uint32_t start_offset = 0U;
  uint32_t length = kExpectedFlashBytes;

  char query[96]{};
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
    char val[24]{};
    if (httpd_query_key_value(query, "offset", val, sizeof(val)) == ESP_OK) {
      start_offset = static_cast<uint32_t>(std::strtoul(val, nullptr, 10));
    }
    if (httpd_query_key_value(query, "size", val, sizeof(val)) == ESP_OK) {
      length = static_cast<uint32_t>(std::strtoul(val, nullptr, 10));
    }
  }
  if (start_offset > kExpectedFlashBytes ||
      length > (kExpectedFlashBytes - start_offset)) {
    return httpd_resp_send_err(
        req, HTTPD_400_BAD_REQUEST, "Invalid offset/size");
  }

  httpd_resp_set_type(req, "application/octet-stream");
  const uint32_t end_offset = start_offset + length;
  for (uint32_t offset = start_offset; offset < end_offset;) {
    TouchOtaActivity();
    const uint32_t rem = end_offset - offset;
    const uint32_t step =
        rem < sizeof(s_chunk) ? rem : static_cast<uint32_t>(sizeof(s_chunk));
    if (esp_flash_read(nullptr, s_chunk, offset, step) != ESP_OK) {
      return httpd_resp_send_err(
          req, HTTPD_500_INTERNAL_SERVER_ERROR, "esp_flash_read failed");
    }
    if (httpd_resp_send_chunk(
            req, reinterpret_cast<const char*>(s_chunk), step) != ESP_OK) {
      return ESP_FAIL;
    }
    offset += step;
  }
  return httpd_resp_send_chunk(req, nullptr, 0);
}

esp_err_t HandlePostConfirm(httpd_req_t* req) {
  const bool ok = g_rollback_guard.ConfirmImage();
  httpd_resp_set_type(req, "application/json");
  const char* body = ok ? "{\"confirmed\":true}" : "{\"confirmed\":false}";
  return httpd_resp_send(req, body, static_cast<ssize_t>(std::strlen(body)));
}

esp_err_t HandlePostRollback(httpd_req_t* req) {
  httpd_resp_set_type(req, "application/json");
  (void)httpd_resp_sendstr(req, "{\"rolling_back\":true}");
  vTaskDelay(pdMS_TO_TICKS(150));
  (void)g_boot_ctrl.RollbackToPreviousSlotAndReboot();
  return ESP_OK;
}

void StartControlHttpServer() {
  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.server_port = kHttpControlPort;
  config.stack_size = 8192;
  config.max_uri_handlers = 8;
  httpd_handle_t server = nullptr;
  if (httpd_start(&server, &config) != ESP_OK) {
    ESP_LOGE(kLogTag, "Failed starting HTTP server on :%u", kHttpControlPort);
    return;
  }
  const httpd_uri_t info_uri = {
      .uri = "/api/info",
      .method = HTTP_GET,
      .handler = HandleGetInfo,
      .user_ctx = nullptr,
  };
  const httpd_uri_t get_state_uri = {
      .uri = "/api/state",
      .method = HTTP_GET,
      .handler = HandleGetState,
      .user_ctx = nullptr,
  };
  const httpd_uri_t post_state_uri = {
      .uri = "/api/state",
      .method = HTTP_POST,
      .handler = HandlePostState,
      .user_ctx = nullptr,
  };
  const httpd_uri_t flash_uri = {
      .uri = "/api/flash.bin",
      .method = HTTP_GET,
      .handler = HandleGetFlashBin,
      .user_ctx = nullptr,
  };
  const httpd_uri_t confirm_uri = {
      .uri = "/api/confirm",
      .method = HTTP_POST,
      .handler = HandlePostConfirm,
      .user_ctx = nullptr,
  };
  const httpd_uri_t rollback_uri = {
      .uri = "/api/rollback",
      .method = HTTP_POST,
      .handler = HandlePostRollback,
      .user_ctx = nullptr,
  };
  (void)httpd_register_uri_handler(server, &info_uri);
  (void)httpd_register_uri_handler(server, &get_state_uri);
  (void)httpd_register_uri_handler(server, &post_state_uri);
  (void)httpd_register_uri_handler(server, &flash_uri);
  (void)httpd_register_uri_handler(server, &confirm_uri);
  (void)httpd_register_uri_handler(server, &rollback_uri);
}

#ifndef CONFIG_ETH_USE_OPENETH
bool ContainsAsciiCaseInsensitive(const char* haystack, const char* needle) {
  for (size_t i = 0; haystack[i] != '\0'; ++i) {
    size_t j = 0;
    while (needle[j] != '\0' && haystack[i + j] != '\0') {
      const char hc = (haystack[i + j] >= 'A' && haystack[i + j] <= 'Z')
                          ? static_cast<char>(haystack[i + j] + 32)
                          : haystack[i + j];
      if (hc != needle[j]) break;
      ++j;
    }
    if (needle[j] == '\0') return true;
  }
  return false;
}

void TryLoadCustomNvsWifiCredentials(wifi_config_t* sta_cfg) {
  nvs_iterator_t it = nullptr;
  if (nvs_entry_find("nvs", nullptr, NVS_TYPE_STR, &it) != ESP_OK) {
    return;
  }
  char found_ssid[33]{};
  char found_pass[65]{};
  while (it != nullptr) {
    nvs_entry_info_t info{};
    if (nvs_entry_info(it, &info) == ESP_OK) {
      nvs_handle_t h = 0;
      if (nvs_open(info.namespace_name, NVS_READONLY, &h) == ESP_OK) {
        if (found_ssid[0] == '\0' &&
            ContainsAsciiCaseInsensitive(info.key, "ssid")) {
          size_t len = sizeof(found_ssid);
          (void)nvs_get_str(h, info.key, found_ssid, &len);
        } else if (found_pass[0] == '\0' &&
                   (ContainsAsciiCaseInsensitive(info.key, "pass") ||
                    ContainsAsciiCaseInsensitive(info.key, "pwd") ||
                    ContainsAsciiCaseInsensitive(info.key, "psk"))) {
          size_t len = sizeof(found_pass);
          (void)nvs_get_str(h, info.key, found_pass, &len);
        }
        nvs_close(h);
      }
    }
    if (nvs_entry_next(&it) != ESP_OK) {
      break;
    }
  }
  if (it != nullptr) {
    nvs_release_iterator(it);
  }
  if (found_ssid[0] != '\0') {
    std::strncpy(reinterpret_cast<char*>(sta_cfg->sta.ssid),
                 found_ssid,
                 sizeof(sta_cfg->sta.ssid) - 1);
    std::strncpy(reinterpret_cast<char*>(sta_cfg->sta.password),
                 found_pass,
                 sizeof(sta_cfg->sta.password) - 1);
  }
}

void InitReuseNvsWifiStation() {
  (void)nvs_flash_init();
  (void)esp_netif_init();
  (void)esp_event_loop_create_default();
  (void)esp_netif_create_default_wifi_sta();

  wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
  (void)esp_wifi_init(&cfg);
  (void)esp_event_handler_instance_register(
      WIFI_EVENT, ESP_EVENT_ANY_ID, &WifiEventHandler, nullptr, nullptr);
  (void)esp_wifi_set_mode(WIFI_MODE_STA);

  wifi_config_t sta_cfg{};
  (void)esp_wifi_get_config(WIFI_IF_STA, &sta_cfg);
  (void)esp_wifi_set_storage(WIFI_STORAGE_RAM);
  if (sta_cfg.sta.ssid[0] == '\0') {
    TryLoadCustomNvsWifiCredentials(&sta_cfg);
    if (sta_cfg.sta.ssid[0] != '\0') {
      (void)esp_wifi_set_config(WIFI_IF_STA, &sta_cfg);
    }
  }
  (void)esp_wifi_start();
}
#else
void InitQemuOpenEthNetwork() {
  (void)nvs_flash_init();
  (void)esp_netif_init();
  (void)esp_event_loop_create_default();

  esp_netif_config_t netif_cfg = ESP_NETIF_DEFAULT_ETH();
  esp_netif_t* eth_netif = esp_netif_new(&netif_cfg);

  eth_mac_config_t mac_config = ETH_MAC_DEFAULT_CONFIG();
  eth_phy_config_t phy_config = ETH_PHY_DEFAULT_CONFIG();
  phy_config.autonego_timeout_ms = 100;
  esp_eth_mac_t* mac = esp_eth_mac_new_openeth(&mac_config);
  esp_eth_phy_t* phy = esp_eth_phy_new_dp83848(&phy_config);
  esp_eth_config_t eth_config = ETH_DEFAULT_CONFIG(mac, phy);
  esp_eth_handle_t eth_handle = nullptr;
  if (esp_eth_driver_install(&eth_config, &eth_handle) == ESP_OK) {
    (void)esp_netif_attach(eth_netif, esp_eth_new_netif_glue(eth_handle));
    (void)esp_eth_start(eth_handle);
  }
}
#endif

}  // namespace
#endif  // ESP_PLATFORM

}  // namespace open_dlight::esp32_ged7

extern "C" void app_main(void) {
#ifdef ESP_PLATFORM
  using namespace open_dlight::esp32_ged7;
  g_coord_mutex = xSemaphoreCreateMutexStatic(&g_coord_mutex_buf);

  uint8_t mac[6]{};
  (void)esp_read_mac(mac, ESP_MAC_WIFI_STA);
  char mac_hex12[13]{};
  (void)std::snprintf(mac_hex12,
                      sizeof(mac_hex12),
                      "%02X%02X%02X%02X%02X%02X",
                      mac[0],
                      mac[1],
                      mac[2],
                      mac[3],
                      mac[4],
                      mac[5]);
  g_coordinator.SetMacHex12(mac_hex12);

  xTaskCreate(&DeadmanRollbackTask,
              "ota_deadman",
              4096,
              nullptr,
              configMAX_PRIORITIES - 1,
              nullptr);
#ifdef CONFIG_ETH_USE_OPENETH
  InitQemuOpenEthNetwork();
#else
  InitGed7LedcAndGpios();
  InitMegawinUartBridge();
  xTaskCreate(&MegawinUartRxTask, "megawin_uart", 4096, nullptr, 10, nullptr);
  xTaskCreate(&TouchAndPinholeTask, "ged7_touch", 4096, nullptr, 8, nullptr);
  InitReuseNvsWifiStation();
#endif
  xTaskCreate(&PwmAndFxTickTask, "dlight_fx", 4096, nullptr, 9, nullptr);
  StartControlHttpServer();
#endif
}

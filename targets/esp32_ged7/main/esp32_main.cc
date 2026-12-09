// Copyright 2026 The open-dlight Authors
// SPDX-License-Identifier: Apache-2.0
//
// Standalone Pigweed Firmware v0.5.3 for Google dLight (`Model GED7` / `GLAMP001`).
// - Dual-OTA (`ota_0` / `ota_1`) safe: preserves stock `nvs` & `factory_nvs`
//   100% read-only (`WIFI_STORAGE_RAM`), plus physical 3s `GPIO 13` pinhole
//   rollback and `POST /api/rollback`.
// - Cable-free Wireless OTA (`POST /api/ota` on `:3380` + `UPDATE` on `:3333`)
//   with `0xE9` image validation and fail-closed `ota_0` overwrite protection.
// - Automatic Google Home Local Home SDK Reconnection:
//   * Loads `GL_MAC` & `GL_DID` read-only from `factory_nvs` (`google_cfg`)
//     and applies `esp_base_mac_addr_set(GL_MAC)` so DHCP assigns the exact
//     factory MAC/IP registered in Google Home.
//   * Serves RFC 6762 mDNS (`GLAMP_<DID>._ged7._tcp.local.`), UDP `:9478 -> :9487`
//     Nest speaker discovery, and `TCP :3333` (`QUERY_DEVICE_INFO`,
//     `QUERY_DEVICE_STATES`, `EXECUTE`, `UPDATE`) alongside Pigweed `:3380`!

#include <atomic>
#include <cstdint>

#include "modules/rpc_service/rpc_service.h"
#include "web_ui_html.h"

#ifdef ESP_PLATFORM
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/spi_master.h"
#include "driver/uart.h"
#include "esp_app_format.h"
#include "esp_event.h"
#include "esp_flash.h"
#include "esp_http_client.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_rom_gpio.h"
#include "esp_rom_sys.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "soc/gpio_sig_map.h"
#ifdef CONFIG_ETH_USE_OPENETH
#include "esp_eth.h"
#endif
#ifdef CONFIG_BT_NIMBLE_ENABLED
#include "host/ble_hs.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#endif
#include <cerrno>
#include <fcntl.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include "nvs_flash.h"
#endif

namespace open_dlight::esp32_ged7 {

inline constexpr uint32_t kOtaDeadmanTimeoutMs = 60000U;
inline constexpr uint16_t kHttpControlPort = 3380U;
inline constexpr uint16_t kGoogleHomeTcpPort = 3333U;
inline constexpr uint16_t kGoogleHomeUdpProbePort = 9478U;
inline constexpr uint16_t kGoogleHomeUdpReplyPort = 9487U;
inline constexpr uint16_t kMdnsUdpPort = 5353U;
inline constexpr uint32_t kExpectedFlashBytes = 4U * 1024U * 1024U;
inline constexpr uint32_t kFxTickPeriodMs = 20U;  // 50 Hz hardware PWM / FX tick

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
rpc::GoogleHomeIdentity g_gh_identity{};
rpc::TouchGestureTracker g_touch_tracker{};
rpc::PresenceAutoWakeEngine g_presence_engine{};
std::atomic<bool> g_presence_enabled{false};
std::atomic<bool> g_ota_in_progress{false};
std::atomic<uint32_t> g_ipv4_raw{0U};
volatile uint32_t g_ble_adv_seen_count = 0U;
std::atomic<bool> g_mdns_announce_needed{false};

struct WtcTouchDiagnostics {
  volatile bool spi_ready = false;
  volatile uint8_t pre_int0 = 1U;
  volatile uint8_t pre_int1 = 1U;
  volatile uint8_t pre_rx0 = 0xFFU;
  volatile uint8_t pre_rx1 = 0xFFU;
  volatile uint8_t last_rx0 = 0xFFU;
  volatile uint8_t last_rx1 = 0xFFU;
  volatile uint8_t last_valid_rx0 = 0xFFU;
  volatile uint8_t last_valid_rx1 = 0xFFU;
  volatile uint32_t int0_edges = 0U;
  volatile uint32_t int1_edges = 0U;
  volatile uint32_t reinit_count = 0U;
  volatile uint32_t reinit_fail_count = 0U;
};

WtcTouchDiagnostics g_wtc_diag{};
[[maybe_unused]] TaskHandle_t g_touch_task_handle = nullptr;
[[maybe_unused]] volatile bool g_wtc0_irq_latched = false;
[[maybe_unused]] volatile bool g_wtc1_irq_latched = false;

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
  bool CanRollbackToPreviousSlot() const noexcept {
    const esp_partition_t* prev = esp_ota_get_next_update_partition(nullptr);
    if (prev == nullptr) {
      return false;
    }
    esp_app_desc_t desc{};
    return esp_ota_get_partition_description(prev, &desc) == ESP_OK;
  }

  bool RollbackToPreviousSlotAndReboot() noexcept override {
    const esp_partition_t* running = esp_ota_get_running_partition();
    esp_ota_img_states_t st = ESP_OTA_IMG_UNDEFINED;
    if (running != nullptr &&
        esp_ota_get_state_partition(running, &st) == ESP_OK &&
        st == ESP_OTA_IMG_PENDING_VERIFY) {
      (void)esp_ota_mark_app_invalid_rollback_and_reboot();
    }
    const esp_partition_t* prev = esp_ota_get_next_update_partition(nullptr);
    esp_app_desc_t desc{};
    if (prev != nullptr &&
        esp_ota_get_partition_description(prev, &desc) == ESP_OK &&
        esp_ota_set_boot_partition(prev) == ESP_OK) {
      esp_restart();
      return true;
    }
    return false;
  }

  bool MarkCurrentSlotValid() noexcept override {
    return esp_ota_mark_app_valid_cancel_rollback() == ESP_OK;
  }
};

void DeferredRebootTask(void* /*arg*/) {
  vTaskDelay(pdMS_TO_TICKS(50));
  esp_restart();
}

class EspSystemControl final : public rpc::SystemControl {
 public:
  void RebootDevice() noexcept override {
    if (xTaskCreate(&DeferredRebootTask, "usb_reboot", 2048, nullptr, 10, nullptr) !=
        pdPASS) {
      esp_restart();
    }
  }
};

EspMegawinUartSink g_uart_sink;
EspSystemControl g_sys_ctrl;
rpc::DLightCoordinator g_coordinator(&g_uart_sink, &g_sys_ctrl);
EspIdfBootPartitionControl g_boot_ctrl;
rpc::OtaRollbackGuard g_rollback_guard(&g_boot_ctrl,
                                       /*pending_verify=*/false,
                                       kOtaDeadmanTimeoutMs);
std::atomic<int64_t> g_last_activity_us{0};

void TouchOtaActivity() {
  g_last_activity_us.store(esp_timer_get_time(), std::memory_order_release);
}

int HexNibble(char c) noexcept {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}

bool ParseHexMac12(const char* hex12, uint8_t out_mac[6]) noexcept {
  for (int i = 0; i < 6; ++i) {
    const int hi = HexNibble(hex12[i * 2]);
    const int lo = HexNibble(hex12[i * 2 + 1]);
    if (hi < 0 || lo < 0) return false;
    out_mac[i] = static_cast<uint8_t>((hi << 4) | lo);
  }
  return true;
}

bool ReadNvsBlobOrStr(nvs_handle_t h,
                      const char* key,
                      char* out,
                      size_t cap) noexcept {
  if (cap == 0U) return false;
  out[0] = '\0';
  size_t len = cap - 1U;
  if (nvs_get_blob(h, key, out, &len) == ESP_OK && len > 0U) {
    out[std::min(len, cap - 1U)] = '\0';
    return true;
  }
  len = cap;
  if (nvs_get_str(h, key, out, &len) == ESP_OK && len > 0U) {
    out[cap - 1U] = '\0';
    return true;
  }
  return false;
}

void LoadFactoryGoogleIdentityAndApplyMac() {
  (void)nvs_flash_init();
  if (nvs_flash_init_partition("factory_nvs") == ESP_OK) {
    nvs_handle_t h = 0;
    if (nvs_open_from_partition(
            "factory_nvs", "google_cfg", NVS_READONLY, &h) == ESP_OK) {
      char mac_str[20]{};
      if (ReadNvsBlobOrStr(h, "GL_MAC", mac_str, sizeof(mac_str))) {
        uint8_t custom_mac[6]{};
        if (std::strlen(mac_str) >= 12U && ParseHexMac12(mac_str, custom_mac)) {
          (void)esp_base_mac_addr_set(custom_mac);
          for (size_t i = 0; i < 12U; ++i) {
            const char c = mac_str[i];
            g_gh_identity.mac_hex12[i] =
                (c >= 'a' && c <= 'z') ? static_cast<char>(c - 32) : c;
          }
          g_gh_identity.mac_hex12[12] = '\0';
        }
      }
      (void)ReadNvsBlobOrStr(
          h, "GL_DID", g_gh_identity.device_id, sizeof(g_gh_identity.device_id));
      nvs_close(h);
    }
  }
#ifdef CONFIG_ETH_USE_OPENETH
  if (g_gh_identity.device_id[0] == '\0') {
    std::snprintf(
        g_gh_identity.device_id, sizeof(g_gh_identity.device_id), "QEMUDID1");
  }
#endif
}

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

bool TryParseWaveformExact(const char* name,
                           lighting::WaveformKind& out) noexcept {
  if (std::strcmp(name, "none") == 0) {
    out = lighting::WaveformKind::kNone;
    return true;
  }
  if (std::strcmp(name, "breathe") == 0) {
    out = lighting::WaveformKind::kBreathe;
    return true;
  }
  if (std::strcmp(name, "double_pulse") == 0) {
    out = lighting::WaveformKind::kDoublePulse;
    return true;
  }
  if (std::strcmp(name, "candle") == 0) {
    out = lighting::WaveformKind::kCandle;
    return true;
  }
  if (std::strcmp(name, "pomodoro_warmdown") == 0) {
    out = lighting::WaveformKind::kPomodoroWarmdown;
    return true;
  }
  if (std::strcmp(name, "sunrise") == 0) {
    out = lighting::WaveformKind::kSunrise;
    return true;
  }
  return false;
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
  char* endptr = nullptr;
  const unsigned long val = std::strtoul(pos, &endptr, 10);
  if (endptr == nullptr || endptr == pos) {
    return false;
  }
  out = static_cast<uint32_t>(val);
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
  std::snprintf(g_gh_identity.hw_version,
                sizeof(g_gh_identity.hw_version),
                "%s",
                g_hw_rev_str);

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
        const auto prev_st = g_coordinator.state();
        if (g_coordinator.OnMegawinRxBytes(
                std::span<const uint8_t>(rx_buf, static_cast<size_t>(n)))) {
          const auto& cur_st = g_coordinator.state();
          if (cur_st.on != prev_st.on) {
            g_touch_tracker.RecordPowerTap();
          } else if (cur_st.brightness_pct != prev_st.brightness_pct) {
            g_touch_tracker.RecordBrightnessSlide(
                prev_st.brightness_pct, cur_st.brightness_pct);
          } else if (cur_st.slider_0_100 != prev_st.slider_0_100) {
            g_touch_tracker.RecordKelvinSlide(
                prev_st.slider_0_100, cur_st.slider_0_100);
          }
          if (!cur_st.on) {
            g_presence_engine.NotifyManualPowerOff();
          }
          ApplyHardwareLedc(cur_st);
        }
        (void)xSemaphoreGive(g_coord_mutex);
      }
    }
  }
}

uint8_t Wtc401ReadKey(spi_device_handle_t spi, int cs_gpio) {
  spi_transaction_t t{};
  t.flags = SPI_TRANS_USE_RXDATA;
  t.length = 0;
  t.rxlength = 8;
  (void)gpio_set_level(static_cast<gpio_num_t>(cs_gpio), 0);
  esp_rom_delay_us(60);
  const esp_err_t err = spi_device_polling_transmit(spi, &t);
  esp_rom_delay_us(20);
  (void)gpio_set_level(static_cast<gpio_num_t>(cs_gpio), 1);
  return err == ESP_OK ? t.rx_data[0] : 0xFFU;
}

void Wtc401WriteSensitivity(spi_device_handle_t spi,
                            int cs_gpio,
                            uint8_t sensitivity_0_31) {
  spi_transaction_t t{};
  t.flags = SPI_TRANS_USE_TXDATA;
  t.length = 8;
  t.rxlength = 0;
  t.tx_data[0] = static_cast<uint8_t>(sensitivity_0_31 & 0x1FU);
  (void)gpio_set_level(static_cast<gpio_num_t>(cs_gpio), 0);
  esp_rom_delay_us(60);
  (void)spi_device_polling_transmit(spi, &t);
  esp_rom_delay_us(20);
  (void)gpio_set_level(static_cast<gpio_num_t>(cs_gpio), 1);
}

void Wtc401EnterReadOnlyMosiMode() {
  esp_rom_gpio_connect_out_signal(
      kPins.touch_spi_mosi_or_i2c_scl_gpio, SIG_GPIO_OUT_IDX, false, false);
  (void)gpio_set_direction(
      static_cast<gpio_num_t>(kPins.touch_spi_mosi_or_i2c_scl_gpio),
      GPIO_MODE_INPUT);
  (void)gpio_set_pull_mode(
      static_cast<gpio_num_t>(kPins.touch_spi_mosi_or_i2c_scl_gpio),
      GPIO_PULLUP_ONLY);
}

void Wtc401ProgramSensitivityNonDestructive(spi_device_handle_t wtc_spi,
                                            uint8_t sens_0_31) {
  if (wtc_spi == nullptr) {
    return;
  }
  (void)gpio_set_direction(
      static_cast<gpio_num_t>(kPins.touch_spi_mosi_or_i2c_scl_gpio),
      GPIO_MODE_INPUT_OUTPUT);
  esp_rom_gpio_connect_out_signal(
      kPins.touch_spi_mosi_or_i2c_scl_gpio, HSPID_OUT_IDX, false, false);
  esp_rom_delay_us(25);

  Wtc401WriteSensitivity(wtc_spi, kPins.touch_wtc0_cs_gpio, sens_0_31);
  vTaskDelay(pdMS_TO_TICKS(5));
  Wtc401WriteSensitivity(
      wtc_spi, kPins.touch_wtc1_cs_or_tk18_int_gpio, sens_0_31);

  Wtc401EnterReadOnlyMosiMode();
  vTaskDelay(pdMS_TO_TICKS(50));
  g_wtc_diag.last_rx0 = Wtc401ReadKey(wtc_spi, kPins.touch_wtc0_cs_gpio);
  g_wtc_diag.last_rx1 =
      Wtc401ReadKey(wtc_spi, kPins.touch_wtc1_cs_or_tk18_int_gpio);
}

bool Wtc401InitSpiOnce(spi_device_handle_t& wtc_spi) {
  if (wtc_spi != nullptr) {
    return true;
  }
  spi_bus_config_t buscfg{};
  buscfg.mosi_io_num = kPins.touch_spi_mosi_or_i2c_scl_gpio;
  buscfg.miso_io_num = kPins.touch_spi_miso_or_i2c_sda_gpio;
  buscfg.sclk_io_num = kPins.touch_spi_sclk_gpio;
  buscfg.quadwp_io_num = -1;
  buscfg.quadhd_io_num = -1;
  buscfg.data4_io_num = -1;
  buscfg.data5_io_num = -1;
  buscfg.data6_io_num = -1;
  buscfg.data7_io_num = -1;
  buscfg.max_transfer_sz = 8;
  const esp_err_t bus_err =
      spi_bus_initialize(SPI2_HOST, &buscfg, SPI_DMA_DISABLED);
  if (bus_err != ESP_OK && bus_err != ESP_ERR_INVALID_STATE) {
    g_wtc_diag.reinit_fail_count = g_wtc_diag.reinit_fail_count + 1U;
    return false;
  }

  spi_device_interface_config_t devcfg{};
  devcfg.clock_speed_hz = 200000;
  devcfg.mode = 3;
  devcfg.spics_io_num = -1;
  devcfg.flags = SPI_DEVICE_HALFDUPLEX;
  devcfg.queue_size = 1;
  if (spi_bus_add_device(SPI2_HOST, &devcfg, &wtc_spi) != ESP_OK) {
    g_wtc_diag.reinit_fail_count = g_wtc_diag.reinit_fail_count + 1U;
    return false;
  }
  g_wtc_diag.spi_ready = true;
  return true;
}

void IRAM_ATTR Wtc0IntIsrHandler(void* /*arg*/) {
  g_wtc0_irq_latched = true;
  g_wtc_diag.int0_edges = g_wtc_diag.int0_edges + 1U;
  BaseType_t hpw = pdFALSE;
  if (g_touch_task_handle != nullptr) {
    vTaskNotifyGiveFromISR(g_touch_task_handle, &hpw);
  }
  if (hpw == pdTRUE) {
    portYIELD_FROM_ISR();
  }
}

void IRAM_ATTR Wtc1IntIsrHandler(void* /*arg*/) {
  g_wtc1_irq_latched = true;
  g_wtc_diag.int1_edges = g_wtc_diag.int1_edges + 1U;
  BaseType_t hpw = pdFALSE;
  if (g_touch_task_handle != nullptr) {
    vTaskNotifyGiveFromISR(g_touch_task_handle, &hpw);
  }
  if (hpw == pdTRUE) {
    portYIELD_FROM_ISR();
  }
}

void TouchAndPinholeTask(void* /*arg*/) {
  g_touch_task_handle = xTaskGetCurrentTaskHandle();
  spi_device_handle_t wtc_spi = nullptr;
  const bool use_wtc401 = (std::strcmp(g_hw_rev_str, "1.2") == 0);
  if (use_wtc401) {
    gpio_config_t cs_cfg{};
    cs_cfg.pin_bit_mask = (1ULL << kPins.touch_wtc0_cs_gpio) |
                          (1ULL << kPins.touch_wtc1_cs_or_tk18_int_gpio);
    cs_cfg.mode = GPIO_MODE_OUTPUT;
    cs_cfg.pull_up_en = GPIO_PULLUP_ENABLE;
    (void)gpio_config(&cs_cfg);
    (void)gpio_set_level(static_cast<gpio_num_t>(kPins.touch_wtc0_cs_gpio), 1);
    (void)gpio_set_level(
        static_cast<gpio_num_t>(kPins.touch_wtc1_cs_or_tk18_int_gpio), 1);

    gpio_config_t int_cfg{};
    int_cfg.pin_bit_mask =
        (1ULL << kPins.touch_wtc0_int_gpio) | (1ULL << kPins.touch_wtc1_int_gpio);
    int_cfg.mode = GPIO_MODE_INPUT;
    int_cfg.intr_type = GPIO_INTR_NEGEDGE;
    (void)gpio_config(&int_cfg);

    g_wtc_diag.pre_int0 = static_cast<uint8_t>(
        gpio_get_level(static_cast<gpio_num_t>(kPins.touch_wtc0_int_gpio)));
    g_wtc_diag.pre_int1 = static_cast<uint8_t>(
        gpio_get_level(static_cast<gpio_num_t>(kPins.touch_wtc1_int_gpio)));

    if (Wtc401InitSpiOnce(wtc_spi)) {
      Wtc401EnterReadOnlyMosiMode();
      vTaskDelay(pdMS_TO_TICKS(10));
      g_wtc_diag.pre_rx0 = Wtc401ReadKey(wtc_spi, kPins.touch_wtc0_cs_gpio);
      g_wtc_diag.pre_rx1 =
          Wtc401ReadKey(wtc_spi, kPins.touch_wtc1_cs_or_tk18_int_gpio);
      Wtc401ProgramSensitivityNonDestructive(wtc_spi, 31U);
    }

    const esp_err_t isr_err = gpio_install_isr_service(0);
    if (isr_err == ESP_OK || isr_err == ESP_ERR_INVALID_STATE) {
      (void)gpio_isr_handler_add(
          static_cast<gpio_num_t>(kPins.touch_wtc0_int_gpio),
          &Wtc0IntIsrHandler,
          nullptr);
      (void)gpio_isr_handler_add(
          static_cast<gpio_num_t>(kPins.touch_wtc1_int_gpio),
          &Wtc1IntIsrHandler,
          nullptr);
    }
  }

  uint32_t pinhole_held_ms = 0U;
  bool pinhole_rollback_attempted = false;
  uint32_t spi_retry_ms = 0U;
  int64_t last_loop_us = esp_timer_get_time();
  rpc::Wtc401TouchDecoder wtc_decoder{};
  while (true) {
    (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20));
    const int64_t now_us = esp_timer_get_time();
    const uint32_t dt_ms = static_cast<uint32_t>(
        std::clamp<int64_t>((now_us - last_loop_us) / 1000LL, 1LL, 50LL));
    last_loop_us = now_us;

    if (gpio_get_level(static_cast<gpio_num_t>(kPins.pinhole_reset_btn_gpio)) == 0) {
      pinhole_held_ms += dt_ms;
      if (pinhole_held_ms >= 3000U && !pinhole_rollback_attempted) {
        pinhole_rollback_attempted = true;
        ESP_LOGW(kLogTag, "Pinhole held 3s -> rolling back to stock ota_0!");
        (void)g_boot_ctrl.RollbackToPreviousSlotAndReboot();
      }
    } else {
      if (pinhole_held_ms >= 100U && pinhole_held_ms < 2000U) {
        if (xSemaphoreTake(g_coord_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
          g_touch_tracker.RecordPinholeTap();
          (void)xSemaphoreGive(g_coord_mutex);
        }
      }
      pinhole_held_ms = 0U;
      pinhole_rollback_attempted = false;
    }

    if (!use_wtc401) {
      continue;
    }
    if (wtc_spi == nullptr) {
      spi_retry_ms += dt_ms;
      if (spi_retry_ms >= 2000U) {
        spi_retry_ms = 0U;
        if (Wtc401InitSpiOnce(wtc_spi)) {
          Wtc401ProgramSensitivityNonDestructive(wtc_spi, 31U);
        }
      }
      continue;
    }

    const bool irq0 = g_wtc0_irq_latched;
    const bool irq1 = g_wtc1_irq_latched;
    g_wtc0_irq_latched = false;
    g_wtc1_irq_latched = false;

    const bool int0_low =
        (gpio_get_level(static_cast<gpio_num_t>(kPins.touch_wtc0_int_gpio)) == 0);
    const bool int1_low =
        (gpio_get_level(static_cast<gpio_num_t>(kPins.touch_wtc1_int_gpio)) == 0);

    uint8_t d0 = 0xFFU;
    if (int0_low || irq0) {
      d0 = Wtc401ReadKey(wtc_spi, kPins.touch_wtc0_cs_gpio);
      if ((d0 == 0xFFU || d0 == 0x00U) &&
          gpio_get_level(static_cast<gpio_num_t>(kPins.touch_wtc0_int_gpio)) ==
              0) {
        esp_rom_delay_us(120);
        d0 = Wtc401ReadKey(wtc_spi, kPins.touch_wtc0_cs_gpio);
      }
      g_wtc_diag.last_rx0 = d0;
      if (d0 != 0xFFU && d0 != 0x00U) {
        g_wtc_diag.last_valid_rx0 = d0;
      }
    }
    uint8_t d1 = 0xFFU;
    if (int1_low || irq1) {
      d1 = Wtc401ReadKey(wtc_spi, kPins.touch_wtc1_cs_or_tk18_int_gpio);
      if ((d1 == 0xFFU || d1 == 0x00U) &&
          gpio_get_level(static_cast<gpio_num_t>(kPins.touch_wtc1_int_gpio)) ==
              0) {
        esp_rom_delay_us(120);
        d1 = Wtc401ReadKey(wtc_spi, kPins.touch_wtc1_cs_or_tk18_int_gpio);
      }
      g_wtc_diag.last_rx1 = d1;
      if (d1 != 0xFFU && d1 != 0x00U) {
        g_wtc_diag.last_valid_rx1 = d1;
      }
    }

    const bool eff_int0 = int0_low || (irq0 && d0 != 0xFFU && d0 != 0x00U);
    const bool eff_int1 = int1_low || (irq1 && d1 != 0xFFU && d1 != 0x00U);

    bool do_reinit = false;
    if (xSemaphoreTake(g_coord_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
      const auto cur = g_coordinator.state();
      const auto step =
          wtc_decoder.Step(dt_ms, eff_int0, d0, eff_int1, d1, cur);
      do_reinit = step.needs_reinit;
      if (step.has_update) {
        TouchOtaActivity();
        if (step.toggle_power) {
          g_touch_tracker.RecordPowerTap();
        } else if (step.brightness_slid) {
          g_touch_tracker.RecordBrightnessSlide(
              cur.brightness_pct, step.brightness_pct);
        } else if (step.slider_0_100 != cur.slider_0_100) {
          g_touch_tracker.RecordKelvinSlide(
              cur.slider_0_100, step.slider_0_100);
        }
        const auto& st = g_coordinator.NotifyLocalTouchState(
            step.on, step.slider_0_100, step.brightness_pct);
        if (!st.on) {
          g_presence_engine.NotifyManualPowerOff();
        }
        ApplyHardwareLedc(st);
      }
      (void)xSemaphoreGive(g_coord_mutex);
    }
    if (do_reinit) {
      g_wtc_diag.reinit_count = g_wtc_diag.reinit_count + 1U;
      Wtc401ProgramSensitivityNonDestructive(wtc_spi, 31U);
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

void ApplyPresenceActionLocked(rpc::PresenceAction action) noexcept {
  if (action == rpc::PresenceAction::kWakeSunrise) {
    const auto& cfg = g_presence_engine.config();
    const auto& st = g_coordinator.StartWaveformFromHost(
        lighting::WaveformKind::kSunrise,
        cfg.wake_kelvin,
        cfg.wake_brightness_pct,
        3000U,
        1U);
    ApplyHardwareLedc(st);
  } else if (action == rpc::PresenceAction::kAutoPowerOff) {
    lighting::StatePatch p{};
    p.has_on = true;
    p.on = false;
    const auto& st = g_coordinator.SetStateFromHost(p);
    ApplyHardwareLedc(st);
  }
}

bool ProbeAndroidPhoneOnLan(const char* phone_ip) noexcept {
  if (phone_ip == nullptr || phone_ip[0] == '\0') {
    return false;
  }
  sockaddr_in dst{};
  dst.sin_family = AF_INET;
  dst.sin_port = htons(62078U);
  if (inet_aton(phone_ip, &dst.sin_addr) == 0) {
    return false;
  }
  const int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
  if (fd < 0) {
    return false;
  }
  const int flags = fcntl(fd, F_GETFL, 0);
  (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  const int rc =
      connect(fd, reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
  if (rc == 0) {
    close(fd);
    return true;
  }
  if (errno != EINPROGRESS) {
    const bool alive = (errno == ECONNREFUSED);
    close(fd);
    return alive;
  }
  fd_set wfds{};
  FD_ZERO(&wfds);
  FD_SET(fd, &wfds);
  timeval tv{};
  tv.tv_sec = 0;
  tv.tv_usec = 800000;  // 800ms ARP + TCP SYN/RST probe
  bool alive = false;
  if (select(fd + 1, nullptr, &wfds, nullptr, &tv) > 0) {
    int so_err = 0;
    socklen_t slen = sizeof(so_err);
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) == 0) {
      // Both 0 (accepted) and ECONNREFUSED (TCP RST from Android kernel)
      // prove the phone is awake and reachable on the local Wi-Fi!
      alive = (so_err == 0 || so_err == ECONNREFUSED);
    }
  }
  close(fd);
  return alive;
}

void PresenceMonitorTask(void* /*arg*/) {
  uint32_t tick_s = 0U;
  while (true) {
    vTaskDelay(pdMS_TO_TICKS(1000));
    ++tick_s;
    char phone_ip[20]{};
    bool enabled = false;
    int8_t thresh = -68;
    if (xSemaphoreTake(g_coord_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
      const auto& cfg = g_presence_engine.config();
      enabled = cfg.enabled;
      thresh = cfg.rssi_threshold_dbm;
      std::memcpy(phone_ip, cfg.phone_ip, sizeof(phone_ip));
      const uint64_t now_ms =
          static_cast<uint64_t>(esp_timer_get_time() / 1000LL);
      const auto act =
          g_presence_engine.PollIdle(now_ms, g_coordinator.state().on);
      ApplyPresenceActionLocked(act);
      (void)xSemaphoreGive(g_coord_mutex);
    }

    if (enabled && phone_ip[0] != '\0' && (tick_s % 5U) == 0U) {
      if (ProbeAndroidPhoneOnLan(phone_ip)) {
        if (xSemaphoreTake(g_coord_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
          const uint64_t now_ms =
              static_cast<uint64_t>(esp_timer_get_time() / 1000LL);
          const auto act = g_presence_engine.ObserveSignal(
              now_ms, thresh, g_coordinator.state().on);
          ApplyPresenceActionLocked(act);
          (void)xSemaphoreGive(g_coord_mutex);
        }
      }
    }
  }
}

#ifdef CONFIG_BT_NIMBLE_ENABLED
bool AdvPayloadMatchesFilter(const uint8_t* data,
                             uint8_t len,
                             const char* filter) noexcept {
  if (filter[0] == '\0') {
    return true;
  }
  // Check raw ASCII substring or uppercase hex substring in BLE AD structures
  char ascii_buf[64]{};
  char hex_buf[130]{};
  const size_t n = std::min<size_t>(len, 62U);
  for (size_t i = 0; i < n; ++i) {
    const uint8_t b = data[i];
    ascii_buf[i] = (b >= 32U && b < 127U) ? static_cast<char>(b) : '.';
    (void)std::snprintf(hex_buf + i * 2U, 3U, "%02X", b);
  }
  ascii_buf[n] = '\0';
  hex_buf[n * 2U] = '\0';

  char low_filter[32]{};
  for (size_t i = 0; i < sizeof(low_filter) - 1U && filter[i] != '\0'; ++i) {
    low_filter[i] = (filter[i] >= 'A' && filter[i] <= 'Z')
                        ? static_cast<char>(filter[i] + 32)
                        : filter[i];
  }
  for (size_t i = 0; ascii_buf[i] != '\0'; ++i) {
    if (ascii_buf[i] >= 'A' && ascii_buf[i] <= 'Z') {
      ascii_buf[i] = static_cast<char>(ascii_buf[i] + 32);
    }
  }
  for (size_t i = 0; hex_buf[i] != '\0'; ++i) {
    if (hex_buf[i] >= 'A' && hex_buf[i] <= 'Z') {
      hex_buf[i] = static_cast<char>(hex_buf[i] + 32);
    }
  }
  return std::strstr(ascii_buf, low_filter) != nullptr ||
         std::strstr(hex_buf, low_filter) != nullptr;
}

void StartBlePassiveDiscovery();

int BleGapDiscCallback(struct ble_gap_event* event, void* /*arg*/) {
  if (event->type == BLE_GAP_EVENT_DISC) {
    g_ble_adv_seen_count = g_ble_adv_seen_count + 1U;
    if (!g_presence_enabled.load(std::memory_order_relaxed)) {
      return 0;
    }
    if (xSemaphoreTake(g_coord_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
      const auto& cfg = g_presence_engine.config();
      if (cfg.enabled && event->disc.rssi >= cfg.rssi_threshold_dbm &&
          AdvPayloadMatchesFilter(
              event->disc.data, event->disc.length_data, cfg.ble_filter)) {
        const uint64_t now_ms =
            static_cast<uint64_t>(esp_timer_get_time() / 1000LL);
        const auto act = g_presence_engine.ObserveSignal(
            now_ms, event->disc.rssi, g_coordinator.state().on);
        ApplyPresenceActionLocked(act);
      }
      (void)xSemaphoreGive(g_coord_mutex);
    }
  } else if (event->type == BLE_GAP_EVENT_DISC_COMPLETE) {
    StartBlePassiveDiscovery();
  }
  return 0;
}

void StartBlePassiveDiscovery() {
  uint8_t own_addr_type = BLE_OWN_ADDR_PUBLIC;
  (void)ble_hs_id_infer_auto(0, &own_addr_type);
  ble_gap_disc_params dparams{};
  dparams.passive = 1;
  dparams.itvl = 160;   // 100 ms interval
  dparams.window = 40;  // 25 ms window (gentle 25% duty cycle for Wi-Fi coexist)
  dparams.filter_duplicates = 0;
  (void)ble_gap_disc(
      own_addr_type, BLE_HS_FOREVER, &dparams, &BleGapDiscCallback, nullptr);
}

void OnBleSync() { StartBlePassiveDiscovery(); }

void NimbleHostTask(void* /*param*/) {
  nimble_port_run();
  nimble_port_freertos_deinit();
}

void InitBlePresenceObserver() {
  if (nimble_port_init() == ESP_OK) {
    ble_hs_cfg.sync_cb = &OnBleSync;
    nimble_port_freertos_init(&NimbleHostTask);
  }
}
#endif

void DeadmanRollbackTask(void* /*arg*/) {
  TouchOtaActivity();
  while (true) {
    vTaskDelay(pdMS_TO_TICKS(1000));
    const int64_t last_us = g_last_activity_us.load(std::memory_order_acquire);
    const int64_t idle_us = esp_timer_get_time() - last_us;
    const uint32_t idle_ms =
        idle_us > 0 ? static_cast<uint32_t>(idle_us / 1000LL) : 0U;
    (void)g_rollback_guard.PollElapsed(idle_ms);
  }
}

void IpGotEventHandler(void* /*arg*/,
                       esp_event_base_t /*event_base*/,
                       int32_t /*event_id*/,
                       void* event_data) {
  const auto* ev = static_cast<const ip_event_got_ip_t*>(event_data);
  if (ev != nullptr) {
    g_ipv4_raw.store(ev->ip_info.ip.addr, std::memory_order_release);
    g_mdns_announce_needed.store(true, std::memory_order_release);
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

void PullHttpOtaTask(void* arg) {
  char url[256]{};
  if (arg != nullptr) {
    std::snprintf(url, sizeof(url), "%s", static_cast<const char*>(arg));
    std::free(arg);
  }
  if (url[0] == '\0') {
    vTaskDelete(nullptr);
    return;
  }

  const esp_partition_t* next = esp_ota_get_next_update_partition(nullptr);
  // Protect factory stock Google_Lamp in `ota_0` on TCP :3333 UPDATE!
  if (next == nullptr || std::strcmp(next->label, "ota_0") == 0) {
    ESP_LOGW(kLogTag, "Refusing TCP :3333 UPDATE into factory partition ota_0");
    vTaskDelete(nullptr);
    return;
  }
  if (g_ota_in_progress.exchange(true, std::memory_order_acq_rel)) {
    vTaskDelete(nullptr);
    return;
  }

  esp_http_client_config_t hcfg{};
  hcfg.url = url;
  hcfg.timeout_ms = 10000;
  esp_http_client_handle_t client = esp_http_client_init(&hcfg);
  if (client != nullptr && esp_http_client_open(client, 0) == ESP_OK) {
    (void)esp_http_client_fetch_headers(client);
    if (esp_http_client_get_status_code(client) == 200) {
      esp_ota_handle_t ota_h = 0;
      uint8_t buf[2048]{};
      bool started = false;
      bool ok = true;
      while (true) {
        TouchOtaActivity();
        const int r =
            esp_http_client_read(client, reinterpret_cast<char*>(buf), sizeof(buf));
        if (r < 0) {
          ok = false;
          break;
        }
        if (r == 0) {
          break;
        }
        if (!started) {
          if (buf[0] != ESP_IMAGE_HEADER_MAGIC ||
              esp_ota_begin(next, OTA_WITH_SEQUENTIAL_WRITES, &ota_h) != ESP_OK) {
            ok = false;
            break;
          }
          started = true;
        }
        if (esp_ota_write(ota_h, buf, static_cast<size_t>(r)) != ESP_OK) {
          ok = false;
          break;
        }
      }
      if (started && ok && esp_ota_end(ota_h) == ESP_OK &&
          esp_ota_set_boot_partition(next) == ESP_OK) {
        esp_http_client_cleanup(client);
        vTaskDelay(pdMS_TO_TICKS(150));
        esp_restart();
      } else if (started) {
        (void)esp_ota_abort(ota_h);
      }
    }
  }
  if (client != nullptr) {
    esp_http_client_cleanup(client);
  }
  g_ota_in_progress.store(false, std::memory_order_release);
  vTaskDelete(nullptr);
}

void GoogleHomeTcpServerTask(void* /*arg*/) {
  const int listen_fd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
  if (listen_fd < 0) {
    vTaskDelete(nullptr);
    return;
  }
  int opt = 1;
  (void)setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  addr.sin_port = htons(kGoogleHomeTcpPort);
  if (bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
      listen(listen_fd, 4) != 0) {
    close(listen_fd);
    vTaskDelete(nullptr);
    return;
  }

  static uint8_t s_rx[1536]{};
  static uint8_t s_tx[512]{};
  while (true) {
    sockaddr_in cli_addr{};
    socklen_t cli_len = sizeof(cli_addr);
    const int fd =
        accept(listen_fd, reinterpret_cast<sockaddr*>(&cli_addr), &cli_len);
    if (fd < 0) {
      vTaskDelay(pdMS_TO_TICKS(50));
      continue;
    }
    timeval tv{};
    tv.tv_sec = 3;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    const int n = recv(fd, s_rx, sizeof(s_rx) - 1U, 0);
    if (n > 0) {
      s_rx[n] = '\0';
      TouchOtaActivity();
      size_t resp_n = 0U;
      bool is_update = false;
      if (xSemaphoreTake(g_coord_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        bool changed = false;
        resp_n = rpc::HandleGoogleHomeTcpRequest(
            std::span<const uint8_t>(s_rx, static_cast<size_t>(n)),
            g_gh_identity,
            g_coordinator,
            s_tx,
            changed,
            &is_update);
        if (changed) {
          if (!g_coordinator.state().on) {
            g_presence_engine.NotifyManualPowerOff();
          }
          ApplyHardwareLedc(g_coordinator.state());
        }
        (void)xSemaphoreGive(g_coord_mutex);
      }
      if (resp_n > 0U) {
        (void)send(fd, s_tx, resp_n, 0);
        if (is_update) {
          const char* req_str = reinterpret_cast<const char*>(s_rx);
          const char* upos = std::strstr(req_str, "\"url\"");
          if (upos != nullptr) {
            const char* q1 = std::strchr(upos + 5, '"');
            const char* q2 = q1 != nullptr ? std::strchr(q1 + 1, '"') : nullptr;
            if (q1 != nullptr && q2 != nullptr && q2 > q1 + 1 &&
                static_cast<size_t>(q2 - q1) < 250U) {
              auto* heap_url = static_cast<char*>(std::calloc(256, 1));
              if (heap_url != nullptr) {
                std::memcpy(heap_url, q1 + 1, static_cast<size_t>(q2 - q1 - 1));
                if (xTaskCreate(
                        &PullHttpOtaTask, "gh_pull_ota", 6144, heap_url, 5, nullptr) !=
                    pdPASS) {
                  std::free(heap_url);
                }
              }
            }
          }
        }
      }
    }
    close(fd);
  }
}

void GoogleHomeUdpDiscoveryTask(void* /*arg*/) {
  const int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
  if (sock < 0) {
    vTaskDelete(nullptr);
    return;
  }
  int opt = 1;
  (void)setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

  sockaddr_in bind_addr{};
  bind_addr.sin_family = AF_INET;
  bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);
  bind_addr.sin_port = htons(kGoogleHomeUdpProbePort);
  if (bind(sock, reinterpret_cast<sockaddr*>(&bind_addr), sizeof(bind_addr)) != 0) {
    close(sock);
    vTaskDelete(nullptr);
    return;
  }

  uint8_t rx[128]{};
  uint8_t tx[192]{};
  while (true) {
    sockaddr_in peer{};
    socklen_t peer_len = sizeof(peer);
    const int n = recvfrom(
        sock, rx, sizeof(rx), 0, reinterpret_cast<sockaddr*>(&peer), &peer_len);
    if (n <= 0) {
      continue;
    }
    const size_t reply_len = rpc::HandleGoogleHomeUdpProbe(
        std::span<const uint8_t>(rx, static_cast<size_t>(n)), g_gh_identity, tx);
    if (reply_len > 0U) {
      peer.sin_port = htons(kGoogleHomeUdpReplyPort);
      (void)sendto(sock,
                   tx,
                   reply_len,
                   0,
                   reinterpret_cast<const sockaddr*>(&peer),
                   sizeof(peer));
    }
  }
}

void GoogleHomeMdnsTask(void* /*arg*/) {
  const int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
  if (sock < 0) {
    vTaskDelete(nullptr);
    return;
  }
  int opt = 1;
  (void)setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

  sockaddr_in bind_addr{};
  bind_addr.sin_family = AF_INET;
  bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);
  bind_addr.sin_port = htons(kMdnsUdpPort);
  if (bind(sock, reinterpret_cast<sockaddr*>(&bind_addr), sizeof(bind_addr)) != 0) {
    close(sock);
    vTaskDelete(nullptr);
    return;
  }

  ip_mreq mreq{};
  mreq.imr_multiaddr.s_addr = inet_addr("224.0.0.251");
  mreq.imr_interface.s_addr = htonl(INADDR_ANY);
  (void)setsockopt(sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq));
  uint8_t loop = 0U;
  (void)setsockopt(sock, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof(loop));

  timeval tv{};
  tv.tv_sec = 1;
  (void)setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

  sockaddr_in mcast_dest{};
  mcast_dest.sin_family = AF_INET;
  mcast_dest.sin_addr.s_addr = inet_addr("224.0.0.251");
  mcast_dest.sin_port = htons(kMdnsUdpPort);

  static uint8_t s_rx[512]{};
  static uint8_t s_tx[512]{};
  uint32_t secs_since_announce = 0U;
  while (true) {
    const uint32_t raw_ip = g_ipv4_raw.load(std::memory_order_acquire);
    rpc::GoogleHomeIdentity snap_id = g_gh_identity;
    snap_id.ipv4[0] = static_cast<uint8_t>(raw_ip & 0xFFU);
    snap_id.ipv4[1] = static_cast<uint8_t>((raw_ip >> 8U) & 0xFFU);
    snap_id.ipv4[2] = static_cast<uint8_t>((raw_ip >> 16U) & 0xFFU);
    snap_id.ipv4[3] = static_cast<uint8_t>((raw_ip >> 24U) & 0xFFU);

    if (snap_id.ipv4[0] != 0U &&
        (g_mdns_announce_needed.exchange(false, std::memory_order_acq_rel) ||
         secs_since_announce >= 30U)) {
      secs_since_announce = 0U;
      // Re-join multicast after Wi-Fi STA IP is assigned
      (void)setsockopt(sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq));
      const size_t pkt_len = rpc::BuildGed7MdnsResponse(snap_id, s_tx);
      if (pkt_len > 0U) {
        (void)sendto(sock,
                     s_tx,
                     pkt_len,
                     0,
                     reinterpret_cast<const sockaddr*>(&mcast_dest),
                     sizeof(mcast_dest));
      }
    }

    sockaddr_in peer{};
    socklen_t peer_len = sizeof(peer);
    const int n = recvfrom(sock,
                           s_rx,
                           sizeof(s_rx),
                           0,
                           reinterpret_cast<sockaddr*>(&peer),
                           &peer_len);
    if (n > 0 && snap_id.ipv4[0] != 0U &&
        rpc::IsGed7MdnsQuery(
            std::span<const uint8_t>(s_rx, static_cast<size_t>(n)),
            snap_id)) {
      const size_t pkt_len = rpc::BuildGed7MdnsResponse(snap_id, s_tx);
      if (pkt_len > 0U) {
        (void)sendto(sock,
                     s_tx,
                     pkt_len,
                     0,
                     reinterpret_cast<const sockaddr*>(&mcast_dest),
                     sizeof(mcast_dest));
        (void)sendto(sock,
                     s_tx,
                     pkt_len,
                     0,
                     reinterpret_cast<const sockaddr*>(&peer),
                     peer_len);
      }
    } else if (n < 0) {
      ++secs_since_announce;
    }
  }
}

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

ssize_t SafeJsonLen(int raw_len, size_t cap) noexcept {
  if (raw_len <= 0 || cap == 0U) {
    return 0;
  }
  return static_cast<ssize_t>(
      std::min<size_t>(static_cast<size_t>(raw_len), cap - 1U));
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
  if (xSemaphoreTake(g_coord_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
    return httpd_resp_send_err(
        req, HTTPD_500_INTERNAL_SERVER_ERROR, "Coordinator busy");
  }
  st = g_coordinator.state();
  (void)xSemaphoreGive(g_coord_mutex);

  char json[704]{};
  const int len = std::snprintf(
      json,
      sizeof(json),
      "{\"project\":\"open_dlight\",\"version\":\"%s\",\"hw_rev\":\"%s\","
      "\"mac_address\":\"%02X:%02X:%02X:%02X:%02X:%02X\","
      "\"google_home_bridge\":%s,"
      "\"running_partition\":\"%s\",\"next_partition\":\"%s\","
      "\"flash_size_bytes\":%lu,\"pending_verify\":%s,\"on\":%s,"
      "\"brightness_pct\":%u,\"color_temp_kelvin\":%u,"
      "\"warm_pwm_permille\":%u,\"cool_pwm_permille\":%u,\"waveform\":\"%s\"}",
      rpc::kOpenDLightVersion,
      g_hw_rev_str,
      mac[0],
      mac[1],
      mac[2],
      mac[3],
      mac[4],
      mac[5],
      g_gh_identity.device_id[0] != '\0' ? "true" : "false",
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
  return httpd_resp_send(req, json, SafeJsonLen(len, sizeof(json)));
}

esp_err_t HandleGetState(httpd_req_t* req) {
  TouchOtaActivity();
  lighting::ComputedState st{};
  if (xSemaphoreTake(g_coord_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
    return httpd_resp_send_err(
        req, HTTPD_500_INTERNAL_SERVER_ERROR, "Coordinator busy");
  }
  st = g_coordinator.state();
  (void)xSemaphoreGive(g_coord_mutex);
  char json[320]{};
  const int len = FormatStateJson(json, sizeof(json), st);
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, json, SafeJsonLen(len, sizeof(json)));
}

esp_err_t HandleGetTouch(httpd_req_t* req) {
  TouchOtaActivity();
  char query[96]{};
  char sim[24]{};
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
    (void)httpd_query_key_value(query, "simulate_gesture", sim, sizeof(sim));
  }

  uint32_t seq = 0U;
  rpc::TouchGesture gest = rpc::TouchGesture::kNone;
  lighting::ComputedState st{};
  if (xSemaphoreTake(g_coord_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
    return httpd_resp_send_err(
        req, HTTPD_500_INTERNAL_SERVER_ERROR, "Coordinator busy");
  }
  if (std::strcmp(sim, "power_tap") == 0) {
    g_touch_tracker.RecordSimulated(rpc::TouchGesture::kPowerTap);
  } else if (std::strcmp(sim, "slider_down") == 0) {
    g_touch_tracker.RecordSimulated(rpc::TouchGesture::kSliderDown);
  } else if (std::strcmp(sim, "slider_up") == 0) {
    g_touch_tracker.RecordSimulated(rpc::TouchGesture::kSliderUp);
  }
  seq = g_touch_tracker.touch_seq();
  gest = g_touch_tracker.last_gesture();
  st = g_coordinator.state();
  (void)xSemaphoreGive(g_coord_mutex);

#ifndef CONFIG_ETH_USE_OPENETH
  const bool cur_int0_low =
      (gpio_get_level(static_cast<gpio_num_t>(kPins.touch_wtc0_int_gpio)) == 0);
  const bool cur_int1_low =
      (gpio_get_level(static_cast<gpio_num_t>(kPins.touch_wtc1_int_gpio)) == 0);
#else
  const bool cur_int0_low = false;
  const bool cur_int1_low = false;
#endif
  const unsigned long uptime_s =
      static_cast<unsigned long>(esp_timer_get_time() / 1000000LL);
  const int reset_reason = static_cast<int>(esp_reset_reason());

  char json[512]{};
  const int len = std::snprintf(
      json,
      sizeof(json),
      "{\"touch_seq\":%lu,\"last_gesture\":\"%s\",\"on\":%s,"
      "\"brightness_pct\":%u,\"color_temp_kelvin\":%u,"
      "\"wtc_spi_ready\":%s,\"int0_low\":%s,\"int1_low\":%s,"
      "\"int0_edges\":%lu,\"int1_edges\":%lu,"
      "\"pre_int0\":%u,\"pre_int1\":%u,\"pre_rx0\":%u,\"pre_rx1\":%u,"
      "\"last_rx0\":%u,\"last_rx1\":%u,"
      "\"last_valid_rx0\":%u,\"last_valid_rx1\":%u,"
      "\"reinit_count\":%lu,\"reinit_fail_count\":%lu,"
      "\"uptime_s\":%lu,\"reset_reason\":%d}",
      static_cast<unsigned long>(seq),
      rpc::TouchGestureName(gest),
      st.on ? "true" : "false",
      static_cast<unsigned>(st.brightness_pct),
      static_cast<unsigned>(st.color_temp_kelvin),
      g_wtc_diag.spi_ready ? "true" : "false",
      cur_int0_low ? "true" : "false",
      cur_int1_low ? "true" : "false",
      static_cast<unsigned long>(g_wtc_diag.int0_edges),
      static_cast<unsigned long>(g_wtc_diag.int1_edges),
      static_cast<unsigned>(g_wtc_diag.pre_int0),
      static_cast<unsigned>(g_wtc_diag.pre_int1),
      static_cast<unsigned>(g_wtc_diag.pre_rx0),
      static_cast<unsigned>(g_wtc_diag.pre_rx1),
      static_cast<unsigned>(g_wtc_diag.last_rx0),
      static_cast<unsigned>(g_wtc_diag.last_rx1),
      static_cast<unsigned>(g_wtc_diag.last_valid_rx0),
      static_cast<unsigned>(g_wtc_diag.last_valid_rx1),
      static_cast<unsigned long>(g_wtc_diag.reinit_count),
      static_cast<unsigned long>(g_wtc_diag.reinit_fail_count),
      uptime_s,
      reset_reason);
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, json, SafeJsonLen(len, sizeof(json)));
}

int FormatPresenceJson(char* buf, size_t cap) noexcept {
  const auto& cfg = g_presence_engine.config();
  return std::snprintf(
      buf,
      cap,
      "{\"enabled\":%s,\"present\":%s,\"rssi_threshold_dbm\":%d,"
      "\"last_rssi_dbm\":%d,\"auto_off_timeout_s\":%lu,\"wake_kelvin\":%u,"
      "\"wake_brightness_pct\":%u,\"ble_filter\":\"%s\",\"phone_ip\":\"%s\","
      "\"ble_adv_seen_count\":%lu}",
      cfg.enabled ? "true" : "false",
      g_presence_engine.is_present() ? "true" : "false",
      static_cast<int>(cfg.rssi_threshold_dbm),
      static_cast<int>(g_presence_engine.last_rssi_dbm()),
      static_cast<unsigned long>(cfg.auto_off_timeout_ms / 1000U),
      static_cast<unsigned>(cfg.wake_kelvin),
      static_cast<unsigned>(cfg.wake_brightness_pct),
      cfg.ble_filter,
      cfg.phone_ip,
      static_cast<unsigned long>(g_ble_adv_seen_count));
}

esp_err_t HandleGetPresence(httpd_req_t* req) {
  TouchOtaActivity();
  char json[384]{};
  if (xSemaphoreTake(g_coord_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
    return httpd_resp_send_err(
        req, HTTPD_500_INTERNAL_SERVER_ERROR, "Coordinator busy");
  }
  const int len = FormatPresenceJson(json, sizeof(json));
  (void)xSemaphoreGive(g_coord_mutex);
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, json, SafeJsonLen(len, sizeof(json)));
}

bool ParseJsonSignedInt(const char* body, const char* key, int& out) noexcept {
  const char* pos = std::strstr(body, key);
  if (pos == nullptr) return false;
  pos += std::strlen(key);
  while (*pos == ' ' || *pos == ':' || *pos == '\t') ++pos;
  if ((*pos < '0' || *pos > '9') && *pos != '-') return false;
  char* endptr = nullptr;
  const long val = std::strtol(pos, &endptr, 10);
  if (endptr == nullptr || endptr == pos || (endptr == pos + 1 && *pos == '-')) {
    return false;
  }
  out = static_cast<int>(val);
  return true;
}

bool ParseJsonStrField(const char* body,
                       const char* key,
                       char* out,
                       size_t cap) noexcept {
  const char* pos = std::strstr(body, key);
  if (pos == nullptr || cap == 0U) return false;
  pos += std::strlen(key);
  while (*pos == ' ' || *pos == ':' || *pos == '\t') ++pos;
  if (*pos != '"') return false;
  ++pos;
  size_t w = 0U;
  while (*pos != '\0' && *pos != '"' && w + 1U < cap) {
    const auto uch = static_cast<unsigned char>(*pos++);
    if (uch < 0x20U || uch == '\\') {
      out[0] = '\0';
      return false;
    }
    out[w++] = static_cast<char>(uch);
  }
  out[w] = '\0';
  return *pos == '"';
}

esp_err_t HandlePostPresence(httpd_req_t* req) {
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

  char new_phone_ip[20]{};
  bool has_phone_ip = false;
  if (std::strstr(body, "\"phone_ip\"") != nullptr) {
    if (!ParseJsonStrField(
            body, "\"phone_ip\"", new_phone_ip, sizeof(new_phone_ip))) {
      return httpd_resp_send_err(
          req, HTTPD_400_BAD_REQUEST, "Invalid phone_ip string");
    }
    if (new_phone_ip[0] != '\0') {
      in_addr dummy{};
      if (inet_aton(new_phone_ip, &dummy) == 0) {
        return httpd_resp_send_err(
            req, HTTPD_400_BAD_REQUEST, "phone_ip must be a valid IPv4 address");
      }
    }
    has_phone_ip = true;
  }

  char json[384]{};
  if (xSemaphoreTake(g_coord_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
    return httpd_resp_send_err(
        req, HTTPD_500_INTERNAL_SERVER_ERROR, "Coordinator busy");
  }
  rpc::PresenceConfig cfg = g_presence_engine.config();
  bool en = cfg.enabled;
  if (ParseJsonBoolField(body, "\"enabled\"", en)) {
    cfg.enabled = en;
  }
  int rssi_val = 0;
  if (ParseJsonSignedInt(body, "\"rssi_threshold_dbm\"", rssi_val)) {
    cfg.rssi_threshold_dbm =
        static_cast<int8_t>(std::clamp(rssi_val, -100, -25));
  }
  uint32_t timeout_s = 0U;
  if (ParseJsonIntField(body, "\"auto_off_timeout_s\"", timeout_s)) {
    cfg.auto_off_timeout_ms =
        std::clamp<uint32_t>(timeout_s, 5U, 86400U) * 1000U;
  }
  uint32_t wk_k = 0U;
  if (ParseJsonIntField(body, "\"wake_kelvin\"", wk_k)) {
    cfg.wake_kelvin = static_cast<uint16_t>(
        std::clamp<uint32_t>(wk_k, lighting::kMinKelvin, lighting::kMaxKelvin));
  }
  uint32_t wk_b = 0U;
  if (ParseJsonIntField(body, "\"wake_brightness_pct\"", wk_b)) {
    cfg.wake_brightness_pct =
        static_cast<uint8_t>(std::clamp<uint32_t>(wk_b, 1U, 100U));
  }
  (void)ParseJsonStrField(
      body, "\"ble_filter\"", cfg.ble_filter, sizeof(cfg.ble_filter));
  if (has_phone_ip) {
    std::memcpy(cfg.phone_ip, new_phone_ip, sizeof(cfg.phone_ip));
  }
  g_presence_engine.Configure(cfg);
  g_presence_enabled.store(cfg.enabled, std::memory_order_release);

  int sim_rssi = 0;
  if (ParseJsonSignedInt(body, "\"simulate_rssi\"", sim_rssi)) {
    const uint64_t now_ms =
        static_cast<uint64_t>(esp_timer_get_time() / 1000LL);
    const auto act = g_presence_engine.ObserveSignal(
        now_ms,
        static_cast<int8_t>(std::clamp(sim_rssi, -120, 0)),
        g_coordinator.state().on);
    ApplyPresenceActionLocked(act);
  }

  const int len = FormatPresenceJson(json, sizeof(json));
  (void)xSemaphoreGive(g_coord_mutex);
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, json, SafeJsonLen(len, sizeof(json)));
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

  char wf_name[32]{};
  bool has_wf_field = false;
  lighting::WaveformKind wf_kind = lighting::WaveformKind::kNone;
  if (std::strstr(body, "\"waveform\"") != nullptr) {
    if (!ParseJsonStrField(body, "\"waveform\"", wf_name, sizeof(wf_name)) ||
        !TryParseWaveformExact(wf_name, wf_kind)) {
      return httpd_resp_send_err(
          req, HTTPD_400_BAD_REQUEST, "Unknown waveform name");
    }
    has_wf_field = true;
  }

  if (xSemaphoreTake(g_coord_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
    return httpd_resp_send_err(
        req, HTTPD_500_INTERNAL_SERVER_ERROR, "Coordinator busy");
  }
  lighting::ComputedState updated{};
  if (has_wf_field && wf_kind != lighting::WaveformKind::kNone) {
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
        static_cast<uint16_t>(
            std::clamp<uint32_t>(k, lighting::kMinKelvin, lighting::kMaxKelvin)),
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
      patch.color_temp_kelvin = static_cast<uint16_t>(
          std::clamp<uint32_t>(k_val, lighting::kMinKelvin, lighting::kMaxKelvin));
    }
    updated = g_coordinator.SetStateFromHost(patch);
    if (patch.has_on && !patch.on) {
      g_presence_engine.NotifyManualPowerOff();
    }
  }
  ApplyHardwareLedc(updated);
  (void)xSemaphoreGive(g_coord_mutex);

  char json[320]{};
  const int len = FormatStateJson(json, sizeof(json), updated);
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, json, SafeJsonLen(len, sizeof(json)));
}

esp_err_t HandlePostOta(httpd_req_t* req) {
  TouchOtaActivity();
  const esp_partition_t* next = esp_ota_get_next_update_partition(nullptr);
  if (next == nullptr) {
    return httpd_resp_send_err(
        req, HTTPD_500_INTERNAL_SERVER_ERROR, "No passive OTA partition");
  }

  bool allow_ota0 = false;
  char query[96]{};
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
    char val[12]{};
    if (httpd_query_key_value(query, "allow_overwrite_ota0", val, sizeof(val)) ==
        ESP_OK) {
      allow_ota0 = (std::strcmp(val, "1") == 0 || std::strcmp(val, "true") == 0);
    }
  }
  if (std::strcmp(next->label, "ota_0") == 0 && !allow_ota0) {
    httpd_resp_set_status(req, "409 Conflict");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(
        req,
        "{\"error\":\"Refusing to overwrite factory ota_0 without "
        "?allow_overwrite_ota0=1; roll back to ota_0 first (POST /api/rollback "
        "+ wifi-ota --via-tcp-3333) or pass --allow-overwrite-ota0\"}");
  }

  const size_t total = req->content_len;
  if (total < 65536U || total > next->size) {
    return httpd_resp_send_err(
        req, HTTPD_400_BAD_REQUEST, "Invalid firmware image size");
  }
  if (g_ota_in_progress.exchange(true, std::memory_order_acq_rel)) {
    return httpd_resp_send_err(
        req, HTTPD_500_INTERNAL_SERVER_ERROR, "OTA already in progress");
  }

  static uint8_t s_ota_buf[4096]{};
  esp_ota_handle_t ota_handle = 0;
  bool begun = false;
  size_t remaining = total;

  while (remaining > 0U) {
    TouchOtaActivity();
    const size_t want =
        remaining < sizeof(s_ota_buf) ? remaining : sizeof(s_ota_buf);
    const int r =
        httpd_req_recv(req, reinterpret_cast<char*>(s_ota_buf), want);
    if (r <= 0) {
      if (begun) (void)esp_ota_abort(ota_handle);
      g_ota_in_progress.store(false, std::memory_order_release);
      return httpd_resp_send_err(
          req, HTTPD_400_BAD_REQUEST, "Truncated OTA upload");
    }
    if (!begun) {
      if (s_ota_buf[0] != ESP_IMAGE_HEADER_MAGIC) {
        g_ota_in_progress.store(false, std::memory_order_release);
        return httpd_resp_send_err(
            req, HTTPD_400_BAD_REQUEST, "Missing 0xE9 ESP-IDF image magic");
      }
      if (esp_ota_begin(next, OTA_WITH_SEQUENTIAL_WRITES, &ota_handle) !=
          ESP_OK) {
        g_ota_in_progress.store(false, std::memory_order_release);
        return httpd_resp_send_err(
            req, HTTPD_500_INTERNAL_SERVER_ERROR, "esp_ota_begin failed");
      }
      begun = true;
    }
    if (esp_ota_write(ota_handle, s_ota_buf, static_cast<size_t>(r)) != ESP_OK) {
      (void)esp_ota_abort(ota_handle);
      g_ota_in_progress.store(false, std::memory_order_release);
      return httpd_resp_send_err(
          req, HTTPD_500_INTERNAL_SERVER_ERROR, "esp_ota_write failed");
    }
    remaining -= static_cast<size_t>(r);
  }

  if (esp_ota_end(ota_handle) != ESP_OK ||
      esp_ota_set_boot_partition(next) != ESP_OK) {
    g_ota_in_progress.store(false, std::memory_order_release);
    return httpd_resp_send_err(
        req, HTTPD_400_BAD_REQUEST, "OTA image digest/set_boot failed");
  }

  char resp[192]{};
  const int rlen = std::snprintf(
      resp,
      sizeof(resp),
      "{\"ota_staged\":true,\"target_partition\":\"%s\",\"bytes_written\":%lu,"
      "\"rebooting\":true}",
      next->label,
      static_cast<unsigned long>(total));
  httpd_resp_set_type(req, "application/json");
  (void)httpd_resp_send(req, resp, SafeJsonLen(rlen, sizeof(resp)));
  vTaskDelay(pdMS_TO_TICKS(200));
  esp_restart();
  return ESP_OK;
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
  if (!g_boot_ctrl.CanRollbackToPreviousSlot()) {
    return httpd_resp_send_err(
        req, HTTPD_500_INTERNAL_SERVER_ERROR, "No valid previous OTA image");
  }
  httpd_resp_set_type(req, "application/json");
  (void)httpd_resp_sendstr(req, "{\"rolling_back\":true}");
  vTaskDelay(pdMS_TO_TICKS(150));
  (void)g_boot_ctrl.RollbackToPreviousSlotAndReboot();
  return ESP_OK;
}

esp_err_t HandleGetWebUi(httpd_req_t* req) {
  TouchOtaActivity();
  httpd_resp_set_type(req, "text/html; charset=utf-8");
  httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
  return httpd_resp_send(
      req,
      open_dlight::web_ui::kWebRemoteHtml,
      static_cast<ssize_t>(sizeof(open_dlight::web_ui::kWebRemoteHtml) - 1U));
}

void StartControlHttpServer() {
  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.server_port = kHttpControlPort;
  config.stack_size = 8192;
  config.max_uri_handlers = 14;
  httpd_handle_t server = nullptr;
  if (httpd_start(&server, &config) != ESP_OK) {
    ESP_LOGE(kLogTag, "Failed starting HTTP server on :%u", kHttpControlPort);
    return;
  }
  const httpd_uri_t uris[] = {
      {"/", HTTP_GET, HandleGetWebUi, nullptr},
      {"/api/info", HTTP_GET, HandleGetInfo, nullptr},
      {"/api/state", HTTP_GET, HandleGetState, nullptr},
      {"/api/state", HTTP_POST, HandlePostState, nullptr},
      {"/api/touch", HTTP_GET, HandleGetTouch, nullptr},
      {"/api/presence", HTTP_GET, HandleGetPresence, nullptr},
      {"/api/presence", HTTP_POST, HandlePostPresence, nullptr},
      {"/api/ota", HTTP_POST, HandlePostOta, nullptr},
      {"/api/flash.bin", HTTP_GET, HandleGetFlashBin, nullptr},
      {"/api/confirm", HTTP_POST, HandlePostConfirm, nullptr},
      {"/api/rollback", HTTP_POST, HandlePostRollback, nullptr},
  };
  for (const auto& u : uris) {
    (void)httpd_register_uri_handler(server, &u);
  }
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
  char ssid_ns[16]{};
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
          if (nvs_get_str(h, info.key, found_ssid, &len) == ESP_OK &&
              found_ssid[0] != '\0') {
            std::snprintf(ssid_ns, sizeof(ssid_ns), "%s", info.namespace_name);
          }
        } else if (found_pass[0] == '\0' &&
                   (ssid_ns[0] == '\0' ||
                    std::strcmp(ssid_ns, info.namespace_name) == 0) &&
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
    const size_t slen = std::min<size_t>(std::strlen(found_ssid), sizeof(sta_cfg->sta.ssid));
    std::memset(sta_cfg->sta.ssid, 0, sizeof(sta_cfg->sta.ssid));
    std::memcpy(sta_cfg->sta.ssid, found_ssid, slen);
    const size_t plen =
        std::min<size_t>(std::strlen(found_pass), sizeof(sta_cfg->sta.password) - 1U);
    std::memset(sta_cfg->sta.password, 0, sizeof(sta_cfg->sta.password));
    std::memcpy(sta_cfg->sta.password, found_pass, plen);
  }
}

void InitReuseNvsWifiStation() {
  (void)esp_netif_init();
  (void)esp_event_loop_create_default();
  esp_netif_t* netif = esp_netif_create_default_wifi_sta();
  if (netif != nullptr && g_gh_identity.device_id[0] != '\0') {
    char host_buf[36]{};
    (void)std::snprintf(
        host_buf, sizeof(host_buf), "GLAMP_%s", g_gh_identity.device_id);
    (void)esp_netif_set_hostname(netif, host_buf);
  }

  wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
  (void)esp_wifi_init(&cfg);
  (void)esp_event_handler_instance_register(
      WIFI_EVENT, ESP_EVENT_ANY_ID, &WifiEventHandler, nullptr, nullptr);
  (void)esp_event_handler_instance_register(
      IP_EVENT, IP_EVENT_STA_GOT_IP, &IpGotEventHandler, nullptr, nullptr);

  // Snapshot stored STA credentials from NVS before switching storage to RAM so
  // `esp_wifi_set_mode` never mutates flash `nvs.net80211`!
  wifi_config_t sta_cfg{};
  (void)esp_wifi_get_config(WIFI_IF_STA, &sta_cfg);
  (void)esp_wifi_set_storage(WIFI_STORAGE_RAM);
  (void)esp_wifi_set_mode(WIFI_MODE_STA);
  if (sta_cfg.sta.ssid[0] == '\0') {
    TryLoadCustomNvsWifiCredentials(&sta_cfg);
  }
  if (sta_cfg.sta.ssid[0] != '\0') {
    (void)esp_wifi_set_config(WIFI_IF_STA, &sta_cfg);
  }
  (void)esp_wifi_start();
}
#else
void InitQemuOpenEthNetwork() {
  (void)esp_netif_init();
  (void)esp_event_loop_create_default();
  (void)esp_event_handler_instance_register(
      IP_EVENT, IP_EVENT_ETH_GOT_IP, &IpGotEventHandler, nullptr, nullptr);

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

  // Must run BEFORE esp_wifi_init() so GL_MAC overrides the STA MAC!
  LoadFactoryGoogleIdentityAndApplyMac();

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
  if (std::strcmp(g_gh_identity.mac_hex12, "000000000000") == 0) {
    std::memcpy(g_gh_identity.mac_hex12, mac_hex12, 13U);
  }

  // Only arm the 60s deadman rollback timer when bootloader marked image
  // PENDING_VERIFY (or in QEMU integration test mode), so cold 24V power-cycles
  // stay permanently on ota_1 while 3s GPIO 13 pinhole + /api/rollback remain ready!
  esp_ota_img_states_t ota_state = ESP_OTA_IMG_UNDEFINED;
  const esp_partition_t* running = esp_ota_get_running_partition();
  bool arm_deadman =
      (running != nullptr &&
       esp_ota_get_state_partition(running, &ota_state) == ESP_OK &&
       ota_state == ESP_OTA_IMG_PENDING_VERIFY);
#ifdef CONFIG_ETH_USE_OPENETH
  arm_deadman = true;
#endif
  g_rollback_guard.Arm(arm_deadman, kOtaDeadmanTimeoutMs);

  xTaskCreate(&DeadmanRollbackTask,
              "ota_deadman",
              4096,
              nullptr,
              configMAX_PRIORITIES - 1,
              nullptr);
#ifdef CONFIG_ETH_USE_OPENETH
  g_coordinator.SetDeviceIdentity(g_gh_identity.device_id, g_hw_rev_str);
  InitQemuOpenEthNetwork();
#else
  InitGed7LedcAndGpios();
  g_coordinator.SetDeviceIdentity(g_gh_identity.device_id, g_hw_rev_str);
  InitMegawinUartBridge();
  xTaskCreate(&MegawinUartRxTask, "megawin_uart", 4096, nullptr, 10, nullptr);
  xTaskCreate(&TouchAndPinholeTask, "ged7_touch", 4096, nullptr, 8, nullptr);
  InitReuseNvsWifiStation();
#ifdef CONFIG_BT_NIMBLE_ENABLED
  InitBlePresenceObserver();
#endif
#endif
  xTaskCreate(&PwmAndFxTickTask, "dlight_fx", 4096, nullptr, 9, nullptr);
  xTaskCreate(&PresenceMonitorTask, "dlight_pres", 4096, nullptr, 5, nullptr);
  xTaskCreate(&GoogleHomeTcpServerTask, "gh_tcp_3333", 6144, nullptr, 6, nullptr);
  xTaskCreate(&GoogleHomeUdpDiscoveryTask, "gh_udp_9478", 4096, nullptr, 5, nullptr);
  xTaskCreate(&GoogleHomeMdnsTask, "gh_mdns_5353", 4096, nullptr, 5, nullptr);
  StartControlHttpServer();
#endif
}

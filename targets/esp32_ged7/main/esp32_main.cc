// Copyright 2026 The open-dlight Authors
// SPDX-License-Identifier: Apache-2.0
//
// ESP32 GED7 Dual-OTA application (`ota_0` / `ota_1` safe).
// - Preserves factory `nvs` Wi-Fi credentials & stock Google `ota_0` partition.
// - Runs `OtaRollbackGuard` (60s deadman timer) that automatically reverts
//   `otadata` back to stock `ota_0` unless disarmed after verified 4 MiB backup.
// - Serves `/api/info`, `/api/flash.bin` (4 MiB SPI flash readback),
//   `/api/confirm`, and `/api/rollback` on HTTP port 3380.

#include <cstdint>

#include "modules/rpc_service/rpc_service.h"

#ifdef ESP_PLATFORM
#include <cstdio>
#include <cstdlib>
#include <cstring>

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
#include "freertos/task.h"
#include "nvs_flash.h"
#endif

namespace open_dlight::esp32_ged7 {

inline constexpr uint32_t kOtaDeadmanTimeoutMs = 60000U;
inline constexpr uint16_t kHttpControlPort = 3380U;
inline constexpr uint32_t kExpectedFlashBytes = 4U * 1024U * 1024U;

struct Ged7BoardPins {
  int megawin_uart_tx_gpio = -1;  // Extracted from `/api/flash.bin` stock ota_0
  int megawin_uart_rx_gpio = -1;  // Extracted from `/api/flash.bin` stock ota_0
};

#ifdef ESP_PLATFORM
namespace {

constexpr const char* kLogTag = "open_dlight";

class NullMegawinSink final : public rpc::MegawinTxSink {
 public:
  bool SendMegawinFrame(std::span<const uint8_t> /*frame*/) noexcept override {
    return true;
  }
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

NullMegawinSink g_null_sink;
rpc::DLightCoordinator g_coordinator(&g_null_sink);
EspIdfBootPartitionControl g_boot_ctrl;
rpc::OtaRollbackGuard g_rollback_guard(&g_boot_ctrl,
                                       /*pending_verify=*/true,
                                       kOtaDeadmanTimeoutMs);
volatile int64_t g_last_activity_us = 0;

void TouchOtaActivity() { g_last_activity_us = esp_timer_get_time(); }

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

esp_err_t HandleGetInfo(httpd_req_t* req) {
  uint8_t mac[6]{};
  (void)esp_read_mac(mac, ESP_MAC_WIFI_STA);
  const esp_partition_t* running = esp_ota_get_running_partition();
  const esp_partition_t* next = esp_ota_get_next_update_partition(nullptr);
  uint32_t flash_size = 0;
  (void)esp_flash_get_size(nullptr, &flash_size);

  char json[384]{};
  const int len = std::snprintf(
      json,
      sizeof(json),
      "{\"project\":\"open_dlight\",\"mac_address\":"
      "\"%02X:%02X:%02X:%02X:%02X:%02X\",\"running_partition\":\"%s\","
      "\"next_partition\":\"%s\",\"flash_size_bytes\":%lu,"
      "\"pending_verify\":%s,\"on\":%s,\"brightness_pct\":%u}",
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
      g_coordinator.state().on ? "true" : "false",
      static_cast<unsigned>(g_coordinator.state().brightness_pct));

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
  (void)httpd_register_uri_handler(server, &flash_uri);
  (void)httpd_register_uri_handler(server, &confirm_uri);
  (void)httpd_register_uri_handler(server, &rollback_uri);
}

#ifndef CONFIG_ETH_USE_OPENETH
void InitReuseNvsWifiStation() {
  // Never erase NVS: preserve factory calibration & existing Wi-Fi credentials.
  (void)nvs_flash_init();
  (void)esp_netif_init();
  (void)esp_event_loop_create_default();
  (void)esp_netif_create_default_wifi_sta();

  wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
  (void)esp_wifi_init(&cfg);
  (void)esp_event_handler_instance_register(
      WIFI_EVENT, ESP_EVENT_ANY_ID, &WifiEventHandler, nullptr, nullptr);
  (void)esp_wifi_set_mode(WIFI_MODE_STA);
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
  xTaskCreate(&open_dlight::esp32_ged7::DeadmanRollbackTask,
              "ota_deadman",
              4096,
              nullptr,
              configMAX_PRIORITIES - 1,
              nullptr);
#ifdef CONFIG_ETH_USE_OPENETH
  open_dlight::esp32_ged7::InitQemuOpenEthNetwork();
#else
  open_dlight::esp32_ged7::InitReuseNvsWifiStation();
#endif
  open_dlight::esp32_ged7::StartControlHttpServer();
#endif
}

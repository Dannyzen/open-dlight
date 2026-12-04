# Copyright 2026 The open-dlight Authors
# SPDX-License-Identifier: Apache-2.0

idf_component_register(
    SRCS
        "esp32_main.cc"
        "../../../modules/megawin_codec/megawin_codec.cc"
        "../../../modules/lighting_engine/lighting_engine.cc"
        "../../../modules/rpc_service/rpc_service.cc"
    INCLUDE_DIRS
        "."
        "../../.."
    REQUIRES
        app_update
        bt
        driver
        esp_eth
        esp_event
        esp_http_client
        esp_http_server
        esp_netif
        esp_timer
        esp_wifi
        lwip
        nvs_flash
        spi_flash
)

target_compile_options(${COMPONENT_LIB} PRIVATE -std=gnu++20 -Wall -Wextra -Werror)

# Copyright 2026 The open-dlight Authors
# SPDX-License-Identifier: Apache-2.0
#
# ESP-IDF / Pigweed target wrapper for Google dLight (GED7 / ESP32 4 MiB).
# Links the portable C++20 open_dlight modules with Pigweed pw_rpc, pw_hdlc,
# pw_transfer (wireless OTA), NimBLE GATT, and ESP-IDF LEDC 16-bit PWM drivers.

cmake_minimum_required(VERSION 3.22)

set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../modules")
set(PARTITION_TABLE_CUSTOM_FILENAME "${CMAKE_CURRENT_LIST_DIR}/partitions_open_dlight.csv")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(open_dlight_ged7)

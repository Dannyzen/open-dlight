# Copyright 2026 The open-dlight Authors
# SPDX-License-Identifier: Apache-2.0
#
# ESP-IDF / Pigweed target wrapper for Google dLight (GED7 / ESP32 4 MiB).
# Links the portable C++20 open_dlight modules with HTTP :3380 control/OTA,
# Google Home Local SDK (TCP :3333 / UDP :9478 / mDNS :5353), NimBLE GAP
# proximity observer, WTC401 SPI touch, and 20 kHz 10-bit LEDC PWM drivers.

cmake_minimum_required(VERSION 3.22)

set(PROJECT_VER "0.5.3")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(open_dlight_ged7)

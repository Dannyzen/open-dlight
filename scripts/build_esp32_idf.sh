#!/usr/bin/env bash
# Copyright 2026 The open-dlight Authors
# SPDX-License-Identifier: Apache-2.0
#
# Hermetic ESP32 (GED7 / 4 MiB DIO 40 MHz) Dual-OTA firmware builder using
# Espressif's official multi-arch ESP-IDF v5.3.2 container.
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
IDF_IMAGE="${IDF_IMAGE:-espressif/idf:v5.3.2}"
DOCKER_USER_ARGS=()
if [[ "$(uname -s)" == "Linux" ]]; then
  DOCKER_USER_ARGS=(--user "$(id -u):$(id -g)" -e HOME=/tmp)
fi

docker run --rm \
  "${DOCKER_USER_ARGS[@]+"${DOCKER_USER_ARGS[@]}"}" \
  -v "${REPO_ROOT}:/workspace" \
  -w /workspace/targets/esp32_ged7 \
  "${IDF_IMAGE}" \
  bash -lc "idf.py build"

echo "Built Dual-OTA app image: ${REPO_ROOT}/targets/esp32_ged7/build/open_dlight_ged7.bin"

#!/usr/bin/env bash
# Copyright 2026 The open-dlight Authors
# SPDX-License-Identifier: Apache-2.0
#
# Full-system Xtensa ESP32 QEMU hardware-emulation gate:
# 1. Compiles `open_dlight_ged7` with OpenEth virtual NIC for QEMU (`build_qemu/`).
# 2. Synthesizes a 4 MiB SPI flash image with `open_dlight_ged7` in BOTH `ota_0`
#    and `ota_1`, boots inside `qemu-system-xtensa -machine esp32`, and forwards
#    guest TCP :3380 -> container localhost:13380.
# 3. Verifies live HTTP `GET /api/info`, downloads all 4,194,304 bytes from
#    `GET /api/flash.bin` (`esp_flash_read` on emulated SPI flash!), verifies
#    exact byte-for-byte equality, and verifies `POST /api/confirm` disarms
#    `OtaRollbackGuard`.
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
  bash -lc '
    set -euo pipefail
    idf.py -B build_qemu -DSDKCONFIG="sdkconfig.qemu_merged" \
      -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.qemu" build

    esptool.py --chip esp32 merge_bin -o build_qemu/qemu_4mb.bin --fill-flash-size 4MB \
      --flash_mode dio --flash_freq 40m --flash_size 4MB \
      0x1000 build_qemu/bootloader/bootloader.bin \
      0x8000 build_qemu/partition_table/partition-table.bin \
      0x16000 build_qemu/ota_data_initial.bin \
      0x20000 build_qemu/open_dlight_ged7.bin \
      0x1b0000 build_qemu/open_dlight_ged7.bin

    qemu-system-xtensa -nographic -machine esp32 \
      -drive file=build_qemu/qemu_4mb.bin,if=mtd,format=raw \
      -nic user,model=open_eth,hostfwd=tcp:127.0.0.1:13380-:3380,hostfwd=tcp:127.0.0.1:13333-:3333 \
      > build_qemu/qemu_console.log 2>&1 &
    QEMU_PID=$!
    cleanup() {
      kill -9 "$QEMU_PID" 2>/dev/null || true
      wait "$QEMU_PID" 2>/dev/null || true
      rm -f build_qemu/qemu_4mb.bin sdkconfig.qemu_merged
    }
    trap cleanup EXIT

    python3 -u - <<PY
import json, time, urllib.request, hashlib

for _ in range(40):
    try:
        with urllib.request.urlopen("http://127.0.0.1:13380/api/info", timeout=1.5) as r:
            info = json.loads(r.read().decode("utf-8"))
            break
    except Exception:
        time.sleep(0.25)
else:
    raise RuntimeError("Timed out waiting for ESP32 QEMU HTTP :3380 server")

print("QEMU /api/info:", json.dumps(info))
assert info["project"] == "open_dlight"
assert info["flash_size_bytes"] == 4194304
assert info["pending_verify"] is True

with urllib.request.urlopen("http://127.0.0.1:13380/", timeout=2.0) as r:
    root_html = r.read().decode("utf-8")
    root_ct = r.headers.get("Content-Type", "")
assert "text/html" in root_ct
assert "open-dlight Remote" in root_html
assert "api/state" in root_html
print(f"QEMU GET / Web Remote UI verified ({len(root_html)} bytes HTML)")

with urllib.request.urlopen("http://127.0.0.1:13380/api/flash.bin", timeout=45.0) as r:
    dumped = r.read()
assert len(dumped) == 4194304, f"Expected 4194304B, got {len(dumped)}"
disk_sha = hashlib.sha256(open("build_qemu/qemu_4mb.bin", "rb").read()).hexdigest()
dump_sha = hashlib.sha256(dumped).hexdigest()
print(f"QEMU 4 MiB flash readback SHA-256: {dump_sha} (disk={disk_sha})")
assert dump_sha == disk_sha, "4 MiB flash readback must match emulated SPI flash byte-for-byte!"

req = urllib.request.Request("http://127.0.0.1:13380/api/confirm", method="POST")
with urllib.request.urlopen(req, timeout=2.0) as r:
    conf = json.loads(r.read().decode("utf-8"))
assert conf["confirmed"] is True

with urllib.request.urlopen("http://127.0.0.1:13380/api/info", timeout=2.0) as r:
    info2 = json.loads(r.read().decode("utf-8"))
assert info2["pending_verify"] is False

# Verify standalone lighting state & non-blocking temporal waveform endpoints on ESP32!
st_req = urllib.request.Request(
    "http://127.0.0.1:13380/api/state",
    data=json.dumps({"on": True, "brightness_pct": 80, "color_temp_kelvin": 2800}).encode("utf-8"),
    headers={"Content-Type": "application/json"},
    method="POST",
)
with urllib.request.urlopen(st_req, timeout=2.0) as r:
    st1 = json.loads(r.read().decode("utf-8"))
print("QEMU POST /api/state (steady):", json.dumps(st1))
assert st1["on"] is True
assert st1["brightness_pct"] == 80
assert st1["color_temp_kelvin"] == 2800
assert 0 < st1["warm_pwm_permille"] + st1["cool_pwm_permille"] <= 1050

fx_req = urllib.request.Request(
    "http://127.0.0.1:13380/api/state",
    data=json.dumps({"waveform": "double_pulse", "color_temp_kelvin": 6000, "brightness_pct": 95, "period_ms": 400, "cycles": 1}).encode("utf-8"),
    headers={"Content-Type": "application/json"},
    method="POST",
)
with urllib.request.urlopen(fx_req, timeout=2.0) as r:
    fx1 = json.loads(r.read().decode("utf-8"))
print("QEMU POST /api/state (waveform):", json.dumps(fx1))
assert fx1["waveform"] == "double_pulse"
time.sleep(0.6)
with urllib.request.urlopen("http://127.0.0.1:13380/api/state", timeout=2.0) as r:
    fx_restored = json.loads(r.read().decode("utf-8"))
print("QEMU GET /api/state (after 1-cycle alert):", json.dumps(fx_restored))
assert fx_restored["waveform"] == "none"
assert fx_restored["color_temp_kelvin"] == 2800

# Verify Google Home Local Home SDK TCP :3333 bridge updates Pigweed state!
import socket, struct
with socket.create_connection(("127.0.0.1", 13333), timeout=3.0) as s:
    gh_exec = json.dumps({
        "commandId": "gh_qemu_1",
        "deviceId": "QEMUDID1",
        "commandType": "EXECUTE",
        "commands": [{"on": True}, {"brightness": 77}, {"color": {"temperature": 3600}}],
    }).encode("utf-8")
    s.sendall(gh_exec)
    hdr = s.recv(4)
    (plen,) = struct.unpack(">I", hdr)
    gh_resp = json.loads(s.recv(plen).decode("utf-8"))
print("QEMU Google Home TCP :3333 EXECUTE ->", json.dumps(gh_resp))
assert gh_resp["status"] == "SUCCESS"
assert gh_resp["states"]["brightness"] == 77
assert gh_resp["states"]["color"]["temperature"] == 3600

# Verify v0.4.0 Tap-to-Approve (/api/touch) & Sit-to-Wake Presence (/api/presence)!
with urllib.request.urlopen("http://127.0.0.1:13380/api/touch?simulate_gesture=power_tap", timeout=2.0) as r:
    t_resp = json.loads(r.read().decode("utf-8"))
print("QEMU GET /api/touch ->", json.dumps(t_resp))
assert t_resp["touch_seq"] >= 1
assert t_resp["last_gesture"] == "power_tap"

off_req = urllib.request.Request(
    "http://127.0.0.1:13380/api/state",
    data=json.dumps({"on": False}).encode("utf-8"),
    headers={"Content-Type": "application/json"},
    method="POST",
)
urllib.request.urlopen(off_req, timeout=2.0).read()

pres_req = urllib.request.Request(
    "http://127.0.0.1:13380/api/presence",
    data=json.dumps({"enabled": True, "rssi_threshold_dbm": -65, "simulate_rssi": -55}).encode("utf-8"),
    headers={"Content-Type": "application/json"},
    method="POST",
)
with urllib.request.urlopen(pres_req, timeout=2.0) as r:
    p_resp = json.loads(r.read().decode("utf-8"))
print("QEMU POST /api/presence ->", json.dumps(p_resp))
assert p_resp["enabled"] is True
assert p_resp["present"] is True

with urllib.request.urlopen("http://127.0.0.1:13380/api/state", timeout=2.0) as r:
    woke_st = json.loads(r.read().decode("utf-8"))
print("QEMU GET /api/state (after Sit-to-Wake):", json.dumps(woke_st))
assert woke_st["on"] is True
assert woke_st["waveform"] == "sunrise"

# Verify cable-free wireless POST /api/ota streams open_dlight_ged7.bin into next partition (ota_1)!
app_bin = open("build_qemu/open_dlight_ged7.bin", "rb").read()
ota_req = urllib.request.Request(
    "http://127.0.0.1:13380/api/ota",
    data=app_bin,
    headers={"Content-Type": "application/octet-stream"},
    method="POST",
)
with urllib.request.urlopen(ota_req, timeout=30.0) as r:
    ota_res = json.loads(r.read().decode("utf-8"))
print("QEMU POST /api/ota ->", json.dumps(ota_res))
assert ota_res["ota_staged"] is True
assert ota_res["target_partition"] == "ota_1"
print("QEMU E2E PASSED: /api/info + /api/state + FX + Google Home TCP :3333 + /api/ota + 4 MiB dump verified on Xtensa ESP32!")
PY
  '

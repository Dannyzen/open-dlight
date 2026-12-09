from __future__ import annotations

import json
from pathlib import Path

import pytest

from open_dlight.circadian import compute_circadian_target, slider_to_kelvin
from open_dlight.cli import main
from open_dlight.codec import (
    OPCODE_ACK,
    OPCODE_COMMIT_LUT,
    OPCODE_GET_INFO,
    OPCODE_GET_LUT,
    OPCODE_GET_STATE,
    OPCODE_JSON_OR_LOG,
    OPCODE_REBOOT_ESP32,
    OPCODE_SEND_JSON,
    OPCODE_SET_LUT,
    OPCODE_SET_STATE,
    DeviceInfoPayload,
    PwmLutEntry,
    build_frame,
    decode_usb_json_or_log,
    encode_pwm_lut_payload,
    encode_usb_json_payload,
    pack_hid_output_reports,
)
from open_dlight.installer import EXPECTED_FLASH_SIZE_BYTES, BackupBundle
from open_dlight.tcp_lan import (
    MDNS_SERVICE_TYPE,
    UDP_DISCOVERY_PORT,
    DLightLanClient,
    decode_tcp_response_frame,
    encode_tcp_command,
    mask_sensitive_command,
    parse_mdns_instance_name,
    parse_mdns_txt_records,
)
from open_dlight.usb_hid import DLightUsbClient, MockHIDBackend


def _make_mock_lamp() -> MockHIDBackend:
    backend = MockHIDBackend()
    fields = [
        b"GLAMP001",
        b"GLSN00000001",
        b"Google",
        b"FAKEID01",
        b"FAKETOK1",
        b"001122334455",
    ]
    info_payload = bytes.fromhex("01013000650065") + b"".join(bytes([len(f)]) + f for f in fields)
    lut_payload = encode_pwm_lut_payload(
        1, [PwmLutEntry(warm_duty=i * 2, cool_duty=i * 4) for i in range(100)]
    )

    state = [0, 70, 50]  # Start OFF, temp=70, bright=50

    def responder(opcode: int, payload: bytes, seq: int) -> list[bytes]:
        if opcode == OPCODE_GET_INFO:
            return [build_frame(OPCODE_GET_INFO, info_payload, seq)]
        if opcode == OPCODE_GET_STATE:
            return [build_frame(OPCODE_GET_STATE, bytes(state), seq)]
        if opcode == OPCODE_SET_STATE:
            state[0], state[1], state[2] = payload[0], payload[1], payload[2]
            return [build_frame(OPCODE_ACK, b"", seq)]
        if opcode in (OPCODE_SET_LUT, OPCODE_COMMIT_LUT):
            return [build_frame(OPCODE_ACK, b"", seq)]
        if opcode == OPCODE_GET_LUT:
            # Real hardware replies with 0x07AC (echoed seq) then 0x0714 (device rolling seq)
            return [
                build_frame(OPCODE_ACK, b"", seq),
                build_frame(OPCODE_GET_LUT, lut_payload, 0xC7),
            ]
        if opcode == OPCODE_REBOOT_ESP32:
            # Real hardware (0x0752) calls esp_restart() without 0x07AC, then emits
            # seq=1 0x0712, seq=2 0x0730, and seq=3 0x0742 DHCP IP announcement!
            ip_msg = b"Connected with IP Address: 192.0.2.42"
            ip_payload = len(ip_msg).to_bytes(2, "big") + ip_msg
            return [
                build_frame(0x0712, bytes(state), 0x01),
                build_frame(OPCODE_JSON_OR_LOG, ip_payload, 0x03),
            ]
        if opcode == OPCODE_SEND_JSON:
            req_txt = decode_usb_json_or_log(payload)
            req = json.loads(req_txt)
            # Emit an unrelated concurrent LAN reply with different commandId first to verify
            # strict ADR-0001 commandId correlation on USB 0x0742!
            unrelated = encode_usb_json_payload(
                {"commandId": "other_lan_client", "status": "SUCCESS", "swVersion": "0.0.0"}
            )
            frames = [
                build_frame(OPCODE_ACK, b"", seq),
                build_frame(OPCODE_JSON_OR_LOG, payload, 0x10),
                build_frame(OPCODE_JSON_OR_LOG, unrelated, 0x11),
            ]
            if req.get("deviceId") != "FAKETOK1":
                return frames
            ctype = req.get("commandType")
            resp: dict[str, object] | None = None
            if ctype == "QUERY_DEVICE_INFO":
                resp = {
                    "commandId": req["commandId"],
                    "deviceId": "FAKETOK1",
                    "status": "SUCCESS",
                    "swVersion": "3.0.4",
                    "hwVersion": "1.2",
                    "deviceModel": "GLAMP001",
                }
            elif ctype == "QUERY_DEVICE_STATES":
                resp = {
                    "commandId": req["commandId"],
                    "deviceId": "FAKETOK1",
                    "status": "SUCCESS",
                    "states": {"on": False, "brightness": 50, "color": {"temperature": 3500}},
                }
            elif ctype == "SSID_CONNECT":
                resp = {
                    "commandId": req["commandId"],
                    "deviceId": "FAKETOK1",
                    "status": "SUCCESS" if req.get("ssid") else "FAILED",
                }
            elif ctype == "UPDATE":
                url_str = str(req.get("url") or "")
                if url_str.startswith("http://127.0.0.1:"):
                    import http.client
                    from urllib.parse import urlparse

                    parsed_u = urlparse(url_str)
                    hc = http.client.HTTPConnection(
                        parsed_u.hostname or "127.0.0.1", parsed_u.port or 80, timeout=1.0
                    )
                    try:
                        hc.request(
                            "GET",
                            parsed_u.path or "/",
                            headers={"User-Agent": "ESP32 HTTP Client/1.0"},
                        )
                        _ = hc.getresponse().read()
                    finally:
                        hc.close()
                resp = {
                    "commandId": req["commandId"],
                    "deviceId": "FAKETOK1",
                    "status": "SUCCESS" if url_str else "FAILED",
                    "swVersion": "3.0.4",
                }
            if resp is not None:
                frames.append(build_frame(OPCODE_JSON_OR_LOG, encode_usb_json_payload(resp), 0x11))
            return frames
        return []

    backend.set_responder(responder)
    return backend


def test_usb_client_off_safe_staging_and_cli_commands(
    capsys: pytest.CaptureFixture[str],
    monkeypatch: pytest.MonkeyPatch,
    tmp_path: Path,
) -> None:
    mock = _make_mock_lamp()
    client = DLightUsbClient(mock)

    # Initial state is OFF; updating brightness & temp leaves power OFF!
    updated = client.set_state(power=None, brightness=20, color_temp_raw=30)
    assert updated.power is False
    assert updated.brightness == 20
    assert updated.color_temp_raw == 30

    assert main(["info", "--json"], hid_backend=mock) == 0
    info_json = json.loads(capsys.readouterr().out)
    assert info_json["model"] == "GLAMP001"
    assert "FAKETOK1" not in json.dumps(info_json)

    assert main(["info"], hid_backend=mock) == 0
    assert "GLAMP_FAKEID01" in capsys.readouterr().out

    assert main(["set", "--bright", "65", "--temp", "40", "--json"], hid_backend=mock) == 0
    set_json = json.loads(capsys.readouterr().out)
    assert set_json["power"] is False
    assert set_json["brightness_pct"] == 65

    assert main(["set", "--on", "--bright", "50"], hid_backend=mock) == 0
    assert "50%" in capsys.readouterr().out

    assert main(["state"], hid_backend=mock) == 0
    assert "50%" in capsys.readouterr().out

    assert main(["lut", "--table", "1", "--json"], hid_backend=mock) == 0
    lut_json = json.loads(capsys.readouterr().out)
    assert lut_json["table_id"] == 1
    assert len(lut_json["entries"]) == 100

    assert main(["lut", "--table", "1"], hid_backend=mock) == 0
    assert "PWM LUT #1" in capsys.readouterr().out

    client.set_pwm_lut(1, [PwmLutEntry(warm_duty=i, cool_duty=i) for i in range(100)])

    bpath = tmp_path / "cli.dlight-backup.tar.gz"
    BackupBundle.create(
        bundle_path=bpath,
        flash_bytes=b"\xff" * EXPECTED_FLASH_SIZE_BYTES,
        mac_address="00:11:22:33:44:55",
        usb_info=DeviceInfoPayload(
            header_hex="01",
            model="GLAMP001",
            serial="GLSN00000001",
            manufacturer="Google",
            device_id="FAKEID01",
            mac_address="00:11:22:33:44:55",
        ),
        pwm_lut=None,
    )
    assert main(["verify-backup", str(bpath), "--json"]) == 0
    assert "00:11:22:33:44:55" in capsys.readouterr().out
    assert main(["verify-backup", str(bpath)]) == 0
    assert "VERIFIED OK" in capsys.readouterr().out

    # Enqueue a spontaneous touch event and ESP32 log event for monitor mode
    for rid, rbytes in pack_hid_output_reports(build_frame(0x0712, bytes([1, 50, 90]), seq=0x22)):
        mock.enqueue_input_report(rid, rbytes)
    for rid, rbytes in pack_hid_output_reports(
        build_frame(OPCODE_JSON_OR_LOG, b"\x00\x05hello", seq=0x23)
    ):
        mock.enqueue_input_report(rid, rbytes)
    assert main(["monitor", "--duration", "0.05"], hid_backend=mock) == 0
    mon_out = capsys.readouterr().out
    assert "TOUCH" in mon_out
    assert "ESP32 hello" in mon_out
    assert main(["monitor", "--duration", "0.02", "--raw-chunks"], hid_backend=mock) == 0
    _ = capsys.readouterr()

    # Test analyze-dump CLI subcommand
    dump_file = tmp_path / "fake.bin"
    buf = bytearray(0x9000)
    buf[0x8000:0x8002] = b"\xaa\x50"
    buf[0x8002] = 0x00
    buf[0x8003] = 0x10
    buf[0x8004:0x8008] = (0x20000).to_bytes(4, "little")
    buf[0x8008:0x800C] = (0x1E0000).to_bytes(4, "little")
    buf[0x800C:0x8011] = b"ota_0"
    buf[0x8020:0x8040] = b"\xff" * 32
    dump_file.write_bytes(buf)
    assert main(["analyze-dump", str(dump_file), "--json"]) == 0
    part_json = json.loads(capsys.readouterr().out)
    assert part_json["partitions"][0]["label"] == "ota_0"

    assert main(["analyze-dump", str(dump_file)]) == 0
    assert "ota_0" in capsys.readouterr().out

    # Test USB-to-ESP32 JSON tunnel (0x0741 / 0x0742) & reboot (0x0750)
    esp_info = client.query_esp32_info()
    assert esp_info["swVersion"] == "3.0.4"
    esp_states = client.query_esp32_states()
    assert esp_states["status"] == "SUCCESS"
    wifi_res = client.provision_wifi_usb("TestLab", "fake-pass")
    assert wifi_res["status"] == "SUCCESS"
    ota_res = client.trigger_usb_ota_update("http://192.0.2.1:8080/fw.bin", sw_version="3.0.5")
    assert ota_res["status"] == "SUCCESS"
    assert client.reboot_esp32(wait_for_ip_s=0.1) == "192.0.2.42"

    assert main(["usb-json", "--type", "QUERY_DEVICE_INFO"], hid_backend=mock) == 0
    usb_json_out = capsys.readouterr().out
    assert "3.0.4" in usb_json_out
    assert "FAKETOK1" not in usb_json_out  # Redacted in public CLI output!

    assert main(["reboot", "--wait-ip", "0.1", "--json"], hid_backend=mock) == 0
    assert "192.0.2.42" in capsys.readouterr().out
    assert main(["reboot"], hid_backend=mock) == 0
    assert "ESP32 rebooted" in capsys.readouterr().out

    import io

    monkeypatch.setattr("sys.stdin", io.StringIO("fake-stdin-pass\n"))
    assert main(["wifi-provision", "--ssid", "LabNet", "--password-stdin"], hid_backend=mock) == 0
    assert '"status": "SUCCESS"' in capsys.readouterr().out

    with pytest.raises(TimeoutError, match="ESP32 0x0742"):
        client.send_esp32_json("BOGUS_UNKNOWN_CMD", timeout_s=0.05)

    assert (
        main(
            ["usb-ota-probe", "--advertise-host", "127.0.0.1", "--wait-s", "0.02"],
            hid_backend=mock,
        )
        == 0
    )
    assert '"status": "SUCCESS"' in capsys.readouterr().out

    fw_file = tmp_path / "ota1_app.bin"
    fw_buf = bytearray(512)
    fw_buf[0] = 0xE9
    fw_buf[0x20:0x24] = (0xABCD5432).to_bytes(4, "little")
    fw_buf[0x30:0x36] = b"0.2.0\x00"
    fw_buf[0x50:0x5C] = b"open_dlight\x00"
    fw_file.write_bytes(fw_buf)
    assert (
        main(
            [
                "usb-ota",
                "--firmware",
                str(fw_file),
                "--advertise-host",
                "127.0.0.1",
                "--wait-s",
                "0.02",
                "--i-accept-ota-risk",
            ],
            hid_backend=mock,
        )
        == 0
    )
    assert '"status": "SUCCESS"' in capsys.readouterr().out

    # MockHIDBackend also hard-rejects forbidden Megawin DFU Report ID 0x40
    with pytest.raises(ValueError, match="0x40"):
        mock.send_output_report(0x40, b"\x40" + b"\x00" * 7)

    # Test timeout, reboot timeout (no IP event), and chunk callback on unresponsive mock
    silent_mock = MockHIDBackend()
    seen_chunks: list[int] = []
    silent_client = DLightUsbClient(silent_mock, on_chunk=lambda rid, _p: seen_chunks.append(rid))
    silent_mock.enqueue_input_report(1, b"\x01\x00")
    with pytest.raises(TimeoutError):
        silent_client.request(OPCODE_GET_STATE, expect_opcode=OPCODE_GET_STATE, timeout_s=0.05)
    assert seen_chunks == [1]
    # Enqueue truncated 0x0742 frame during reboot IP wait to exercise skip + None return
    for rid, rbytes in pack_hid_output_reports(build_frame(OPCODE_JSON_OR_LOG, b"\x00", seq=0x09)):
        silent_mock.enqueue_input_report(rid, rbytes)
    assert silent_client.reboot_esp32(wait_for_ip_s=0.06) is None


def test_circadian_and_lan_tcp_codec() -> None:
    horizon = compute_circadian_target(-5.0)
    zenith = compute_circadian_target(90.0)
    assert horizon.color_temp_kelvin == 2600
    assert horizon.color_temp_slider == 100  # Hardware verified: slider=100 is 2600K Warm
    assert horizon.brightness_pct == 50
    assert zenith.color_temp_kelvin == 6000
    assert zenith.color_temp_slider == 0  # Hardware verified: slider=0 is 6000K Cool
    assert zenith.brightness_pct == 100
    assert slider_to_kelvin(0) == 6000
    assert slider_to_kelvin(100) == 2600

    cmd = {"commandType": "SSID_CONNECT", "ssid": "MyNet", "password": "fake-value"}
    masked = mask_sensitive_command(cmd)
    assert masked["password"] == "********"
    assert masked["ssid"] == "********"
    safe_cmd = {"commandType": "QUERY_DEVICE_STATES"}
    assert mask_sensitive_command(safe_cmd) is safe_cmd

    encoded = encode_tcp_command({"commandType": "QUERY_DEVICE_STATES"})
    assert b"QUERY_DEVICE_STATES" in encoded
    with pytest.raises(TypeError) as tcp_exc:
        encode_tcp_command(
            {"commandType": "SSID_CONNECT", "ssid": "TopSecretSsid", "password": object()}
        )
    assert "TopSecretSsid" not in str(tcp_exc.value)

    # Zero-length ACK payload -> synthesized SUCCESS
    assert decode_tcp_response_frame(b"\x00\x00\x00\x00") == {"status": "SUCCESS"}
    body = b'{"status":"SUCCESS","states":{"on":true}}'
    framed = len(body).to_bytes(4, "big") + body
    assert decode_tcp_response_frame(framed)["status"] == "SUCCESS"

    with pytest.raises(ValueError, match=">=4 header bytes"):
        decode_tcp_response_frame(b"\x00\x01")
    with pytest.raises(ValueError, match="exceeds"):
        decode_tcp_response_frame((999999).to_bytes(4, "big"))
    with pytest.raises(ValueError, match="Expected 10 payload bytes"):
        decode_tcp_response_frame((10).to_bytes(4, "big") + b"short")

    bad = b'{"status":"ERROR"}'
    bad_framed = len(bad).to_bytes(4, "big") + bad
    with pytest.raises(ValueError, match="non-SUCCESS"):
        decode_tcp_response_frame(bad_framed)

    assert MDNS_SERVICE_TYPE == "_ged7._tcp.local."
    assert UDP_DISCOVERY_PORT == 9478
    assert parse_mdns_instance_name("GLAMP_FAKEID01._ged7._tcp.local.") == "FAKEID01"
    assert parse_mdns_instance_name("custom_name._ged7._tcp.local.") == "custom_name"

    txt = parse_mdns_txt_records(["HW=1.2", "MAC=001122334455", "FW=3.0.4", "Model=GLAMP001"])
    assert txt == {
        "hw_version": "1.2",
        "mac_address": "00:11:22:33:44:55",
        "sw_version": "3.0.4",
        "model": "GLAMP001",
    }

    # Test DLightLanClient with deterministic in-memory fake roundtripper + off-safe staging!
    lan_state: dict[str, object] = {
        "on": False,
        "brightness": 80,
        "color": {"temperature": 4000},
    }
    sent_commands: list[dict[str, object]] = []

    def fake_tcp_exchange(raw_req: bytes) -> bytes:
        cmd = json.loads(raw_req.decode("utf-8"))
        sent_commands.append(cmd)
        ctype = cmd["commandType"]
        if ctype == "QUERY_DEVICE_INFO":
            resp: dict[str, object] = {
                "commandId": cmd["commandId"],
                "status": "SUCCESS",
                "swVersion": "3.0.4",
                "hwVersion": "1.2",
                "deviceModel": "GLAMP001",
            }
        elif ctype == "QUERY_DEVICE_STATES":
            resp = {"commandId": cmd["commandId"], "status": "SUCCESS", "states": dict(lan_state)}
        elif ctype == "EXECUTE":
            for item in cmd["commands"]:
                if "on" in item:
                    lan_state["on"] = bool(item["on"])
                if "brightness" in item:
                    lan_state["brightness"] = int(item["brightness"])
                if "color" in item:
                    lan_state["color"] = dict(item["color"])
            resp = {"commandId": cmd["commandId"], "status": "SUCCESS", "states": dict(lan_state)}
        else:
            resp = {"status": "ERROR"}
        raw_resp = json.dumps(resp, separators=(",", ":")).encode("utf-8")
        return len(raw_resp).to_bytes(4, "big") + raw_resp

    lan = DLightLanClient("192.0.2.10", "FAKEID01", transport=fake_tcp_exchange)
    assert lan.query_device_info()["swVersion"] == "3.0.4"
    # Off-safe staging on LAN: when lamp is OFF and power=None, do NOT send brightness/temp
    # on stock TCP (which would force the lamp ON in stock firmware v3.0.4)!
    with pytest.raises(RuntimeError, match="stock TCP firmware turns lamp ON"):
        lan.set_state(power=None, brightness=30)
    # Turning ON explicitly succeeds cleanly
    st_after = lan.set_state(power=True, brightness=45, color_temp_kelvin=3200)
    assert st_after["states"]["on"] is True
    assert st_after["states"]["brightness"] == 45

    # Test real loopback TCP socket exchange in DLightLanClient + lan-info CLI
    import socketserver
    import threading

    class LoopbackDLightTcpHandler(socketserver.BaseRequestHandler):
        def handle(self) -> None:
            raw_req = self.request.recv(4096)
            self.request.sendall(fake_tcp_exchange(raw_req))

    mock_for_lan = _make_mock_lamp()
    with socketserver.TCPServer(("127.0.0.1", 0), LoopbackDLightTcpHandler) as tcp_srv:
        tport = tcp_srv.server_address[1]
        threading.Thread(target=tcp_srv.serve_forever, daemon=True).start()
        real_sock_lan = DLightLanClient("127.0.0.1", "FAKETOK1", port=tport)
        assert real_sock_lan.query_device_info()["deviceModel"] == "GLAMP001"
        assert real_sock_lan.query_device_states()["status"] == "SUCCESS"
        assert (
            main(
                ["lan-info", "--host", "127.0.0.1", "--port", str(tport)],
                hid_backend=mock_for_lan,
            )
            == 0
        )
        assert (
            main(
                [
                    "lan-info",
                    "--host",
                    "127.0.0.1",
                    "--port",
                    str(tport),
                    "--device-id",
                    "FAKETOK1",
                ]
            )
            == 0
        )
        tcp_srv.shutdown()

    # Exercise set_state branches when lamp is already ON (power=None updates brightness only)
    st_dim = lan.set_state(power=None, brightness=20)
    assert st_dim["states"]["brightness"] == 20
    st_off = lan.set_state(power=False)
    assert st_off["states"]["on"] is False

    # Enforce ADR-0001 commandId correlation on TCP :3333 responses
    def wrong_id_transport(_raw: bytes) -> bytes:
        wrong = b'{"commandId":"stale_id","status":"SUCCESS"}'
        return len(wrong).to_bytes(4, "big") + wrong

    bad_id_lan = DLightLanClient("192.0.2.10", "FAKEID01", transport=wrong_id_transport)
    with pytest.raises(ValueError, match="Mismatched TCP response commandId"):
        bad_id_lan.query_device_info()
    _ = mock_for_lan

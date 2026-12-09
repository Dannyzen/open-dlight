"""TDD unit tests for the localhost -> ESP32 :3380 Tailscale HTTP reverse proxy."""

from __future__ import annotations

import http.client
import json
import threading
from http.server import BaseHTTPRequestHandler, HTTPServer
from typing import Any

import pytest

from open_dlight.cli import main as cli_main
from open_dlight.web_proxy import LampReverseProxyConfig, create_lamp_proxy_server


def test_web_proxy_forwards_ui_and_blocks_flash_endpoints() -> None:
    lamp_state: dict[str, Any] = {
        "on": False,
        "brightness_pct": 50,
        "color_temp_kelvin": 4000,
        "waveform": "none",
    }

    class FakeEsp32Handler(BaseHTTPRequestHandler):
        def log_message(self, _fmt: str, *_args: object) -> None:
            return

        def do_GET(self) -> None:
            if self.path == "/":
                html = b"<!doctype html><title>open-dlight Remote</title>"
                self.send_response(200)
                self.send_header("Content-Type", "text/html; charset=utf-8")
                self.send_header("Content-Length", str(len(html)))
                self.end_headers()
                self.wfile.write(html)
                return
            if self.path == "/api/state":
                raw = json.dumps(lamp_state).encode("utf-8")
            elif self.path == "/api/info":
                raw = json.dumps({"project": "open_dlight", "version": "0.5.0"}).encode("utf-8")
            else:
                raw = b'{"touch_seq":1}'
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(raw)))
            self.end_headers()
            self.wfile.write(raw)

        def do_POST(self) -> None:
            ln = int(self.headers.get("Content-Length", "0"))
            body = json.loads(self.rfile.read(ln).decode("utf-8"))
            if self.path == "/api/state":
                lamp_state.update(body)
            raw = json.dumps(lamp_state).encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(raw)))
            self.end_headers()
            self.wfile.write(raw)

    upstream = HTTPServer(("127.0.0.1", 0), FakeEsp32Handler)
    upstream_port = upstream.server_address[1]
    threading.Thread(target=upstream.serve_forever, daemon=True).start()

    cfg = LampReverseProxyConfig(
        listen_host="127.0.0.1",
        listen_port=0,
        target_host="127.0.0.1",
        target_port=upstream_port,
        enable_lan_rediscovery=False,
    )
    proxy = create_lamp_proxy_server(cfg)
    proxy_port = proxy.server_address[1]
    threading.Thread(target=proxy.serve_forever, daemon=True).start()

    try:
        conn = http.client.HTTPConnection("127.0.0.1", proxy_port, timeout=3.0)
        # 1. GET / serves HTML UI
        conn.request("GET", "/")
        r_html = conn.getresponse()
        assert r_html.status == 200
        assert "text/html" in (r_html.getheader("Content-Type") or "")
        assert b"open-dlight Remote" in r_html.read()

        # 2. POST /api/state updates lamp state
        payload = json.dumps({"on": True, "brightness_pct": 85, "color_temp_kelvin": 5200})
        conn.request(
            "POST",
            "/api/state",
            body=payload.encode("utf-8"),
            headers={"Content-Type": "application/json"},
        )
        r_st = conn.getresponse()
        assert r_st.status == 200
        updated = json.loads(r_st.read().decode("utf-8"))
        assert updated["on"] is True
        assert updated["color_temp_kelvin"] == 5200

        # 3. Dangerous OTA / raw flash dump / rollback paths are blocked fail-closed (403)
        for blocked_path, method in (
            ("/api/ota", "POST"),
            ("/api/flash.bin", "GET"),
            ("/api/rollback", "POST"),
            ("/unknown", "GET"),
        ):
            conn.request(method, blocked_path, body=b"x" if method == "POST" else None)
            r_blk = conn.getresponse()
            _ = r_blk.read()
            assert r_blk.status in (403, 404)
        conn.close()
    finally:
        proxy.shutdown()
        proxy.server_close()
        upstream.shutdown()
        upstream.server_close()


def test_web_proxy_upstream_unreachable_rediscovery_and_cli(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    # 1. Closed target with rediscovery disabled -> 502 Bad Gateway + empty POST -> 400
    cfg = LampReverseProxyConfig(
        listen_host="127.0.0.1",
        listen_port=0,
        target_host="127.0.0.1",
        target_port=9,
        timeout_s=0.2,
        enable_lan_rediscovery=False,
    )
    proxy = create_lamp_proxy_server(cfg)
    proxy_port = proxy.server_address[1]
    threading.Thread(target=proxy.serve_forever, daemon=True).start()
    try:
        conn = http.client.HTTPConnection("127.0.0.1", proxy_port, timeout=2.0)
        conn.request("GET", "/api/state?view=short")
        resp = conn.getresponse()
        body = json.loads(resp.read().decode("utf-8"))
        assert resp.status == 502
        assert "error" in body

        conn.request("POST", "/api/state", body=b"")
        r400 = conn.getresponse()
        _ = r400.read()
        assert r400.status == 400

        conn.putrequest("POST", "/api/state")
        conn.putheader("Content-Length", "bogus")
        conn.endheaders()
        rbogus = conn.getresponse()
        _ = rbogus.read()
        assert rbogus.status == 400
        conn.close()
    finally:
        proxy.shutdown()
        proxy.server_close()

    # 2. Stale DHCP IP automatically heals via UDP :9478 LAN rediscovery!
    classRecovered = HTTPServer(
        ("127.0.0.1", 0),
        type(
            "H",
            (BaseHTTPRequestHandler,),
            {
                "log_message": lambda *_a: None,
                "do_GET": lambda self: (
                    self.send_response(200),
                    self.send_header("Content-Type", "application/json"),
                    self.send_header("Content-Length", "11"),
                    self.end_headers(),
                    self.wfile.write(b'{"on":true}'),
                ),
            },
        ),
    )
    rec_port = classRecovered.server_address[1]
    threading.Thread(target=classRecovered.serve_forever, daemon=True).start()
    monkeypatch.setattr(
        "open_dlight.web_proxy.probe_lamp_ip_udp",
        lambda **_kw: "127.0.0.1",
    )
    cfg_heal = LampReverseProxyConfig(
        listen_host="127.0.0.1",
        listen_port=0,
        target_host="203.0.113.254",  # Unreachable TEST-NET-3 stale IP -> triggers rediscovery
        target_port=rec_port,
        timeout_s=0.15,
        enable_lan_rediscovery=True,
    )
    proxy_heal = create_lamp_proxy_server(cfg_heal)
    heal_port = proxy_heal.server_address[1]
    threading.Thread(target=proxy_heal.serve_forever, daemon=True).start()
    try:
        conn2 = http.client.HTTPConnection("127.0.0.1", heal_port, timeout=3.0)
        conn2.request("GET", "/api/state")
        r_ok = conn2.getresponse()
        assert r_ok.status == 200
        assert json.loads(r_ok.read().decode("utf-8"))["on"] is True
        conn2.close()
    finally:
        proxy_heal.shutdown()
        proxy_heal.server_close()
        classRecovered.shutdown()
        classRecovered.server_close()

    # 3. Verify CLI `--max-requests 0` hook for `open-dlight web-proxy`
    assert (
        cli_main(
            [
                "web-proxy",
                "--listen-port",
                "0",
                "--target-host",
                "127.0.0.1",
                "--max-requests",
                "0",
            ]
        )
        == 0
    )

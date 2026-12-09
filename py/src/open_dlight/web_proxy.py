"""Zero-dependency localhost HTTP reverse proxy for exposing open-dlight over Tailscale Serve."""

from __future__ import annotations

import http.client
import json
import socket
import threading
from dataclasses import dataclass
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlsplit

from .tcp_lan import UDP_DISCOVERY_PORT, UDP_DISCOVERY_PROBE, UDP_RESPONSE_PORT

ALLOWED_GET_PATHS: frozenset[str] = frozenset(
    {"/", "/api/info", "/api/state", "/api/touch", "/api/presence"}
)
ALLOWED_POST_PATHS: frozenset[str] = frozenset({"/api/state", "/api/presence"})
BLOCKED_ADMIN_PATHS: frozenset[str] = frozenset(
    {"/api/ota", "/api/flash.bin", "/api/rollback", "/api/confirm"}
)
MAX_PROXY_BODY_BYTES = 8192


@dataclass(slots=True)
class LampReverseProxyConfig:
    """Configuration for forwarding localhost HTTP requests to the ESP32 :3380 server."""

    listen_host: str = "127.0.0.1"
    listen_port: int = 13380
    target_host: str = "dlight.local"
    target_port: int = 3380
    timeout_s: float = 4.0
    enable_lan_rediscovery: bool = True


def probe_lamp_ip_udp(*, timeout_s: float = 1.0) -> str | None:
    """Broadcast the Google Home UDP :9478 discovery probe to locate a dLight after DHCP changes."""
    rx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    tx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        rx.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        rx.settimeout(timeout_s)
        rx.bind(("0.0.0.0", UDP_RESPONSE_PORT))  # noqa: S104
        tx.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
        tx.sendto(UDP_DISCOVERY_PROBE, ("255.255.255.255", UDP_DISCOVERY_PORT))
        data, addr = rx.recvfrom(512)
        if b"GLAMP001" in data:
            return str(addr[0])
        return None
    except OSError:
        return None
    finally:
        rx.close()
        tx.close()


def create_lamp_proxy_server(cfg: LampReverseProxyConfig) -> ThreadingHTTPServer:
    """Create a thread-safe HTTP reverse proxy that fail-closes admin/OTA routes."""
    lock = threading.Lock()
    rediscovery_lock = threading.Lock()
    state = {"target_host": cfg.target_host}

    def _forward_once(
        host: str, method: str, path_and_query: str, body: bytes | None
    ) -> tuple[int, str, bytes]:
        conn = http.client.HTTPConnection(host, cfg.target_port, timeout=cfg.timeout_s)
        try:
            headers = {"Connection": "close"}
            if body is not None:
                headers["Content-Type"] = "application/json"
            conn.request(method, path_and_query, body=body, headers=headers)
            resp = conn.getresponse()
            ctype = resp.getheader("Content-Type") or "application/json"
            return resp.status, ctype, resp.read()
        finally:
            conn.close()

    def _forward_with_rediscovery(
        method: str, path_and_query: str, body: bytes | None
    ) -> tuple[int, str, bytes]:
        with lock:
            cur_host = state["target_host"]
        try:
            return _forward_once(cur_host, method, path_and_query, body)
        except OSError:
            if not cfg.enable_lan_rediscovery:
                raise
            with rediscovery_lock:
                with lock:
                    latest_host = state["target_host"]
                if latest_host != cur_host:
                    new_ip: str | None = latest_host
                else:
                    new_ip = probe_lamp_ip_udp(timeout_s=1.0)
                    if new_ip:
                        with lock:
                            state["target_host"] = new_ip
            if not new_ip:
                raise
            return _forward_once(new_ip, method, path_and_query, body)

    class ProxyHandler(BaseHTTPRequestHandler):
        def log_message(self, _fmt: str, *_args: object) -> None:
            return

        def _send_bytes(self, status: int, content_type: str, payload: bytes) -> None:
            self.send_response(status)
            self.send_header("Content-Type", content_type)
            self.send_header("Content-Length", str(len(payload)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(payload)

        def _handle(self, method: str) -> None:
            parsed = urlsplit(self.path)
            clean_path = parsed.path or "/"
            if clean_path in BLOCKED_ADMIN_PATHS:
                err = json.dumps(
                    {"error": "Flash and OTA endpoints are disabled over remote web proxy"}
                ).encode("utf-8")
                self._send_bytes(403, "application/json", err)
                return

            allowed = ALLOWED_GET_PATHS if method == "GET" else ALLOWED_POST_PATHS
            if clean_path not in allowed:
                err = json.dumps({"error": f"Route not exposed: {clean_path}"}).encode("utf-8")
                self._send_bytes(404, "application/json", err)
                return

            body: bytes | None = None
            if method == "POST":
                try:
                    raw_len = int(self.headers.get("Content-Length", "0"))
                except ValueError:
                    raw_len = -1
                if raw_len <= 0 or raw_len > MAX_PROXY_BODY_BYTES:
                    self._send_bytes(
                        400,
                        "application/json",
                        b'{"error":"Invalid request body length"}',
                    )
                    return
                body = self.rfile.read(raw_len)

            target_uri = clean_path if not parsed.query else f"{clean_path}?{parsed.query}"
            try:
                status, ctype, resp_bytes = _forward_with_rediscovery(method, target_uri, body)
                self._send_bytes(status, ctype, resp_bytes)
            except OSError as exc:
                err = json.dumps({"error": f"Lamp unreachable on LAN: {exc}"}).encode("utf-8")
                self._send_bytes(502, "application/json", err)

        def do_GET(self) -> None:
            self._handle("GET")

        def do_POST(self) -> None:
            self._handle("POST")

    srv = ThreadingHTTPServer((cfg.listen_host, cfg.listen_port), ProxyHandler)
    srv.daemon_threads = True
    return srv

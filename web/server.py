#!/usr/bin/env python3
"""Serve the PC interface on loopback. The browser connects directly to the board."""

from __future__ import annotations

import argparse
import ipaddress
import json
import os
import re
import urllib.parse
import webbrowser
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parent
PAGE = ROOT / "static" / "index.html"
SCRIPTS = {"/static/" + name: PAGE.parent / name for name in ("ogg-opus.js", "opus-playback.js")}
DEVICE_META = b'<meta name="device-ws" content="">'
LAN = tuple(map(ipaddress.IPv4Network, ("10.0.0.0/8", "172.16.0.0/12", "192.168.0.0/16")))


def device_endpoint(url: str) -> str:
    """Accept only the firmware's LAN WebSocket route. Never resolve a hostname."""
    if re.fullmatch(r"[0-9.]+", url):
        url = f"ws://{url}:8080/ws"
    match = re.fullmatch(r"ws://([0-9.]+):8080/ws", url)
    if match:
        address = ipaddress.IPv4Address(match[1])
        if any(address in subnet for subnet in LAN):
            return url
    raise ValueError("请指定设备的局域网 IPv4 地址，例如 192.168.1.50")


def loopback_host(host: str) -> str:
    if host == "localhost":
        return "127.0.0.1"
    address = ipaddress.IPv4Address(host)
    if not address.is_loopback:
        raise ValueError("Web 界面仅允许绑定本机回环地址")
    return str(address)


class DisplayServer(ThreadingHTTPServer):
    def __init__(self, address, device_ws: str):
        self.device_ws = device_endpoint(device_ws)
        host, port = address
        super().__init__((loopback_host(host), port), Handler)


class Handler(BaseHTTPRequestHandler):
    server: DisplayServer

    def log_message(self, fmt, *args):
        pass

    def respond(self, body: bytes, mime: str, status=200):
        self.send_response(status)
        self.send_header("Content-Type", mime + "; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.send_header("Content-Security-Policy",
                         "default-src 'none'; base-uri 'none'; frame-ancestors 'none'; "
                         "form-action 'none'; script-src 'self' 'unsafe-inline'; style-src 'unsafe-inline'; "
                         f"img-src data:; connect-src 'self' {self.server.device_ws}")
        self.end_headers()
        self.wfile.write(body)

    def send_json(self, value, status=200):
        self.respond(json.dumps(value, ensure_ascii=False).encode(), "application/json", status)

    def not_found(self):
        self.send_json({"error": "Not found"}, 404)

    do_POST = do_DELETE = not_found

    def do_GET(self):
        path = urllib.parse.unquote(urllib.parse.urlsplit(self.path).path)
        if path in ("/", "/index.html", "/static/index.html"):
            meta = f'<meta name="device-ws" content="{self.server.device_ws}">'.encode()
            self.respond(PAGE.read_bytes().replace(DEVICE_META, meta, 1), "text/html")
        elif path in SCRIPTS:
            self.respond(SCRIPTS[path].read_bytes(), "text/javascript")
        elif path == "/static/audio_debug.html":
            self.send_response(302)
            self.send_header("Location", "/?debug=1")
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
        elif path == "/api/status":
            self.send_json({"display_only": True, "device_ws": self.server.device_ws})
        else:
            self.not_found()


def main():
    parser = argparse.ArgumentParser(description="嵌入式 AI 助手 Web 界面")
    parser.add_argument("--host", type=loopback_host, default="127.0.0.1")
    parser.add_argument("--port", type=int, default=8766)
    parser.add_argument("--no-browser", action="store_true")
    default = os.environ.get("DEVICE_WS") or os.environ.get("ESP32_VOICE_WS")
    parser.add_argument("--device-ws", "--esp32-ws", default=default, required=not default,
                        type=device_endpoint, metavar="192.168.1.50")
    args = parser.parse_args()
    with DisplayServer((args.host, args.port), args.device_ws) as server:
        url = f"http://{args.host}:{server.server_port}/"
        print(f"Web 界面 {url}  设备 {server.device_ws}")
        if not args.no_browser:
            webbrowser.open(url)
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            pass


if __name__ == "__main__":
    main()

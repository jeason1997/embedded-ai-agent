#!/usr/bin/env python3
"""Serve one device UI and a local transcript cache. No outbound network client."""

from __future__ import annotations

import argparse
import ipaddress
import json
import os
import re
import threading
import time
import urllib.parse
import webbrowser
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parent
PAGE = ROOT / "static" / "index.html"
DEVICE_META = b'<meta name="device-ws" content="">'
PROVIDER = re.compile(r"[a-z0-9_-]{1,32}")
CONVERSATION_ID = re.compile(r"[A-Za-z0-9_-]{1,63}")
LEGACY_PROVIDER = "doubao"  # Existing unqualified IDs predate multi-provider firmware.
LAN = tuple(map(ipaddress.IPv4Network, ("10.0.0.0/8", "172.16.0.0/12", "192.168.0.0/16")))


def device_endpoint(url: str) -> str:
    """Accept only the firmware's LAN WebSocket route. Never resolve a hostname."""
    match = re.fullmatch(r"ws://([0-9.]+):8080/ws", url)
    if match:
        address = ipaddress.IPv4Address(match[1])
        if any(address in subnet for subnet in LAN):
            return url
    raise ValueError("请指定设备的局域网 IPv4 地址，例如 ws://192.168.1.50:8080/ws")


class TranscriptCache:
    """Local display history. Only the device owns model-side conversation state."""

    def __init__(self, directory: Path):
        self.index_file = directory / "index.json"
        self.conversations = directory / "conversations"
        self.lock = threading.RLock()

    def _index(self) -> list[dict]:
        try:
            rows = json.loads(self.index_file.read_text("utf-8"))["conversations"]
        except FileNotFoundError:
            return []
        for row in rows:
            row.setdefault("provider", LEGACY_PROVIDER)
            row.setdefault("conversation_id", row["id"])
        return rows

    def _save(self, rows: list[dict]) -> None:
        tmp = self.index_file.with_suffix(".tmp")
        tmp.write_text(json.dumps({"conversations": rows}, ensure_ascii=False), "utf-8")
        os.replace(tmp, self.index_file)

    def _path(self, key: str) -> Path:
        # Keep the original on-disk location for pre-existing transcripts.
        return self.conversations / (re.sub(r"[^A-Za-z0-9_.-]", "_", key) + ".jsonl")

    def list(self) -> list[dict]:
        with self.lock:
            return sorted(self._index(), key=lambda c: c.get("updated", 0), reverse=True)

    def append(self, provider: str, cid: str, user: str, answer: str) -> str:
        if not PROVIDER.fullmatch(provider) or not CONVERSATION_ID.fullmatch(cid):
            raise ValueError("无效的服务商或会话标识")
        if not user.strip() or not answer.strip():
            raise ValueError("问答内容不能为空")
        key = cid if provider == LEGACY_PROVIDER else f"{provider}.{cid}"
        with self.lock:
            self.conversations.mkdir(parents=True, exist_ok=True)
            rows = self._index()
            meta = next((row for row in rows if row["id"] == key), None)
            now = time.time()
            if not meta:
                title = " ".join(user.split())
                meta = {"id": key, "provider": provider, "conversation_id": cid,
                        "title": title[:28] + ("…" if len(title) > 28 else ""),
                        "created": now, "count": 0}
                rows.append(meta)
            with self._path(key).open("a", encoding="utf-8") as f:
                for role, content in (("user", user), ("assistant", answer)):
                    row = {"role": role, "content": content, "time": now}
                    f.write(json.dumps(row, ensure_ascii=False) + "\n")
            meta.update(updated=now, preview=answer[:80], count=meta["count"] + 2)
            self._save(rows)
        return key

    def read(self, key: str, limit: int, before: int | None) -> dict | None:
        with self.lock:
            meta = next((row for row in self._index() if row["id"] == key), None)
            if not meta:
                return None
            total = meta.get("count", 0)
            end = total if before is None else max(0, min(before, total))
            start = max(0, end - max(1, min(limit, 80)))
            messages = []
            path = self._path(key)
            if path.exists():
                with path.open(encoding="utf-8") as f:
                    for i, line in enumerate(f):
                        if i >= end:
                            break
                        if i >= start:
                            messages.append(dict(json.loads(line), index=i))
            return {"conversation": meta, "messages": messages, "total": total,
                    "has_more": start > 0, "next_before": start}

    def remove(self, key: str) -> bool:
        with self.lock:
            rows = self._index()
            kept = [row for row in rows if row["id"] != key]
            if len(kept) == len(rows):
                return False
            self._save(kept)
            self._path(key).unlink(missing_ok=True)
            return True


class DisplayServer(ThreadingHTTPServer):
    def __init__(self, address, device_ws: str, data_dir=ROOT / "data"):
        self.device_ws = device_endpoint(device_ws)
        self.cache = TranscriptCache(data_dir)
        super().__init__(address, Handler)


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
                         "form-action 'none'; script-src 'unsafe-inline'; style-src 'unsafe-inline'; "
                         f"img-src data:; connect-src 'self' {self.server.device_ws}")
        self.end_headers()
        self.wfile.write(body)

    def send_json(self, value, status=200):
        self.respond(json.dumps(value, ensure_ascii=False).encode(), "application/json", status)

    def do_GET(self):
        url = urllib.parse.urlsplit(self.path)
        path = urllib.parse.unquote(url.path)
        query = urllib.parse.parse_qs(url.query)
        if path in ("/", "/index.html", "/static/index.html"):
            # Raw firmware serves the same file with empty content, selecting its own /ws.
            meta = f'<meta name="device-ws" content="{self.server.device_ws}">'.encode()
            self.respond(PAGE.read_bytes().replace(DEVICE_META, meta, 1), "text/html")
        elif path == "/static/audio_debug.html":
            self.send_response(302)
            self.send_header("Location", "/?debug=1")
            self.end_headers()
        elif path == "/api/status":
            self.send_json({"display_only": True, "device_ws": self.server.device_ws})
        elif path == "/api/conversations":
            self.send_json({"conversations": self.server.cache.list()})
        elif path.startswith("/api/messages/"):
            try:
                page = self.server.cache.read(path.removeprefix("/api/messages/"),
                                              int(query.get("limit", ["30"])[0]),
                                              int(query["before"][0]) if "before" in query else None)
            except ValueError:
                self.send_json({"error": "无效的分页参数"}, 400)
                return
            if page:
                self.send_json(page)
            else:
                self.send_json({"error": "找不到本机记录"}, 404)
        else:
            self.send_error(404)

    def do_POST(self):
        if urllib.parse.urlsplit(self.path).path != "/api/history":
            self.send_json({"error": "请通过设备 /ws 发起请求"}, 404)
            return
        try:
            size = int(self.headers.get("Content-Length", "0"))
            if not 0 < size <= 8 * 1024 * 1024 or self.headers.get_content_type() != "application/json":
                raise ValueError
            body = json.loads(self.rfile.read(size))
            fields = [body[k] for k in ("provider", "conversation_id", "user", "assistant")]
            if not all(isinstance(field, str) for field in fields):
                raise ValueError
            key = self.server.cache.append(*fields)
        except (ValueError, KeyError, TypeError):
            self.send_json({"error": "本机记录格式或大小不符合要求"}, 400)
            return
        self.send_json({"id": key})

    def do_DELETE(self):
        path = urllib.parse.unquote(urllib.parse.urlsplit(self.path).path)
        prefix = "/api/conversations/"
        if path.startswith(prefix) and self.server.cache.remove(path.removeprefix(prefix)):
            self.send_json({"local_display_only": True})
        else:
            self.send_json({"error": "找不到本机记录"}, 404)


def main():
    parser = argparse.ArgumentParser(description="嵌入式 AI 助手 Web 界面与本机历史")
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=8765)
    parser.add_argument("--no-browser", action="store_true")
    default = os.environ.get("DEVICE_WS") or os.environ.get("ESP32_VOICE_WS")
    parser.add_argument("--device-ws", "--esp32-ws", default=default, required=not default,
                        type=device_endpoint, metavar="ws://192.168.1.50:8080/ws")
    args = parser.parse_args()
    with DisplayServer((args.host, args.port), args.device_ws) as server:
        host = args.host if args.host != "0.0.0.0" else "127.0.0.1"
        url = f"http://{host}:{server.server_port}/"
        print(f"Web 界面 {url}  设备 {server.device_ws}")
        if not args.no_browser:
            webbrowser.open(url)
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            pass


if __name__ == "__main__":
    main()

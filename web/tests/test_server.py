"""Test the real local HTTP shell and cache. Never connect to, or emulate, a board."""

import json
import sys
import tempfile
import threading
import unittest
from http.client import HTTPConnection
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from server import DEVICE_META, PAGE, DisplayServer, device_endpoint


class DeviceAddressTests(unittest.TestCase):
    def test_only_lan_firmware_endpoint(self):
        for host in ("10.0.0.2", "192.168.0.9", "172.16.0.1", "172.31.255.10"):
            url = f"ws://{host}:8080/ws"
            self.assertEqual(device_endpoint(url), url)
        for url in (
            "wss://api.example.org/ws", "ws://127.0.0.1:8080/ws", "ws://localhost:8080/ws",
            "ws://192.168.0.1:8080/ws?url=other", "ws://192.168.1.2:8080/api",
            "ws://10.1.2.3@192.168.1.1:8080/ws", "ws://172.32.0.1:8080/ws",
            "ws://192.168.0.3:8765/ws", "ws://10.0.0.1:8080/ws#fragment",
        ):
            with self.subTest(url=url), self.assertRaises(ValueError):
                device_endpoint(url)


class DisplayServerTests(unittest.TestCase):
    def setUp(self):
        data = tempfile.TemporaryDirectory()
        self.addCleanup(data.cleanup)
        self.url = "ws://192.168.1.5:8080/ws"
        self.server = DisplayServer(("127.0.0.1", 0), self.url, Path(data.name))
        thread = threading.Thread(target=self.server.serve_forever, args=(0.02,), daemon=True)
        thread.start()
        self.addCleanup(self.server.server_close)
        self.addCleanup(thread.join)
        self.addCleanup(self.server.shutdown)

    def request(self, method, path, body=None, status=200):
        conn = HTTPConnection(*self.server.server_address, timeout=3)
        try:
            payload = json.dumps(body) if body is not None else None
            conn.request(method, path, body=payload, headers={"Content-Type": "application/json"})
            response = conn.getresponse()
            self.assertEqual(response.status, status)
            return response.headers, response.read()
        finally:
            conn.close()

    def test_firmware_and_pc_share_one_page_with_only_one_device_target(self):
        self.assertEqual(PAGE.read_bytes().count(DEVICE_META), 1)
        headers, html = self.request("GET", "/?esp=ws://other.example/ws")
        self.assertNotIn(DEVICE_META, html)
        self.assertNotIn(b"other.example", html)
        self.assertEqual(html.count(self.url.encode()), 1)
        self.assertIn(f"connect-src 'self' {self.url}", headers["Content-Security-Policy"])
        self.assertIn("img-src data:", headers["Content-Security-Policy"])
        headers, _ = self.request("GET", "/static/audio_debug.html", status=302)
        self.assertEqual(headers["Location"], "/?debug=1")

    def test_handler_cannot_chat_or_report_a_device_connection(self):
        self.assertEqual(json.loads(self.request("GET", "/api/status")[1]),
                         {"display_only": True, "device_ws": self.url})
        for action in ("chat", "tts", "asr", "proxy", "simulate", "session"):
            self.request("POST", "/api/" + action, {}, status=404)

    def test_isolated_provider_history_and_pagination(self):
        cid = "a" * 63
        for provider in ("doubao", "qwen"):
            _, body = self.request("POST", "/api/history", {
                "provider": provider, "conversation_id": cid, "user": "记录", "assistant": provider,
            })
            key = json.loads(body)["id"]
            self.assertEqual(key, cid if provider == "doubao" else "qwen." + cid)
        _, body = self.request("GET", "/api/messages/qwen." + cid + "?limit=1")
        page = json.loads(body)
        self.assertTrue(page["has_more"])
        self.assertEqual(page["messages"][0]["content"], "qwen")
        self.assertEqual(page["conversation"]["conversation_id"], cid)
        _, body = self.request("GET", "/api/messages/qwen." + cid + "?before=1")
        self.assertEqual(json.loads(body)["messages"][0]["content"], "记录")
        self.request("DELETE", "/api/conversations/qwen." + cid)
        self.request("GET", "/api/messages/qwen." + cid, status=404)
        _, body = self.request("GET", "/api/messages/" + cid)
        self.assertEqual(json.loads(body)["messages"][-1]["content"], "doubao")

    def test_legacy_cache_remains_readable(self):
        cache = self.server.cache
        cache.index_file.write_text('{"conversations":[{"id":"old","count":1}]}', "utf-8")
        cache.conversations.mkdir()
        (cache.conversations / "old.jsonl").write_text('{"role":"user","content":"old"}\n', "utf-8")
        page = cache.read("old", 30, None)
        self.assertEqual(page["conversation"]["provider"], "doubao")
        self.assertEqual(page["messages"][0]["content"], "old")

    def test_invalid_records_are_not_saved(self):
        record = {"provider": "qwen", "conversation_id": "abc", "user": "a", "assistant": "b"}
        for invalid in ({"provider": ".."}, {"conversation_id": "../index"},
                        {"conversation_id": "x" * 64}, {"assistant": ""}, {"user": 10}):
            self.request("POST", "/api/history", {**record, **invalid}, status=400)
        self.assertEqual(self.server.cache.list(), [])


if __name__ == "__main__":
    unittest.main()

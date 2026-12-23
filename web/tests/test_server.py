"""Test the read-only local HTTP shell without connecting to a device."""

import json
import sys
import tempfile
import threading
import unittest
from http.client import HTTPConnection
from pathlib import Path
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from server import DEVICE_META, PAGE, DisplayServer, device_endpoint, loopback_host


class DeviceAddressTests(unittest.TestCase):
    def test_only_lan_firmware_endpoint(self):
        for host in ("10.0.0.2", "192.168.0.9", "172.16.0.1", "172.31.255.10"):
            url = f"ws://{host}:8080/ws"
            self.assertEqual(device_endpoint(url), url)
            self.assertEqual(device_endpoint(host), url)
        for url in (
            "127.0.0.1", "8.8.8.8", "192.168.0.2:8080", "192.168.0.2/ws",
            "wss://api.example.org/ws", "ws://127.0.0.1:8080/ws", "ws://localhost:8080/ws",
            "ws://192.168.0.1:8080/ws?url=other", "ws://192.168.1.2:8080/api",
            "ws://10.1.2.3@192.168.1.1:8080/ws", "ws://172.32.0.1:8080/ws",
            "ws://192.168.0.3:8765/ws", "ws://10.0.0.1:8080/ws#fragment",
        ):
            with self.subTest(url=url), self.assertRaises(ValueError):
                device_endpoint(url)

    def test_display_only_binds_loopback(self):
        self.assertEqual(loopback_host("localhost"), "127.0.0.1")
        self.assertEqual(loopback_host("127.0.0.2"), "127.0.0.2")
        for host in ("", "0.0.0.0", "192.168.1.21", "8.8.8.8", "example.org"):
            with self.subTest(host=host), self.assertRaises(ValueError):
                DisplayServer((host, 0), "ws://192.168.1.5:8080/ws")


class DisplayServerTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        root = Path(directory.name)
        override = patch("server.ROOT", root)
        override.start()
        self.addCleanup(override.stop)
        self.addCleanup(lambda: self.assertEqual(list(root.iterdir()), []))
        self.url = "ws://192.168.1.5:8080/ws"
        self.server = DisplayServer(("127.0.0.1", 0), self.url)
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
            self.assertEqual(response.headers["Cache-Control"], "no-store")
            return response.headers, response.read()
        finally:
            conn.close()

    def test_local_page_has_only_one_device_target(self):
        self.assertEqual(PAGE.read_bytes().count(DEVICE_META), 1)
        headers, html = self.request("GET", "/?esp=ws://other.example/ws")
        self.assertNotIn(DEVICE_META, html)
        self.assertNotIn(b"other.example", html)
        self.assertEqual(html.count(self.url.encode()), 1)
        self.assertIn(f"connect-src 'self' {self.url}", headers["Content-Security-Policy"])
        self.assertIn("img-src data:", headers["Content-Security-Policy"])
        headers, _ = self.request("GET", "/static/audio_debug.html", status=302)
        self.assertEqual(headers["Location"], "/?debug=1")

    def test_only_local_audio_scripts_are_served(self):
        for name in ("ogg-opus.js", "opus-playback.js"):
            headers, script = self.request("GET", "/static/" + name)
            self.assertTrue(headers["Content-Type"].startswith("text/javascript"))
            self.assertEqual(script, (PAGE.parent / name).read_bytes())
        self.request("GET", "/static/../server.py", status=404)

    def test_handler_cannot_chat_or_report_a_device_connection(self):
        self.assertEqual(json.loads(self.request("GET", "/api/status")[1]),
                         {"display_only": True, "device_ws": self.url})
        for action in ("chat", "tts", "asr", "proxy", "simulate", "session"):
            self.request("POST", "/api/" + action, {}, status=404)
        for path in ("/simulator", "/static/simulator.html", "/api/simulate", "/ws"):
            self.request("GET", path, status=404)

    def test_history_and_data_files_are_unavailable(self):
        record = {"provider": "doubao", "conversation_id": "abc", "user": "a", "assistant": "b"}
        self.request("POST", "/api/history", record, status=404)
        self.request("DELETE", "/api/conversations/abc", status=404)
        for path in ("/api/history", "/api/conversations", "/api/messages/abc?limit=1&before=2",
                     "/data/index.json", "/data/conversations/abc.jsonl", "/static/../data/index.json"):
            with self.subTest(path=path):
                self.request("GET", path, status=404)
        self.assertFalse(hasattr(self.server, "cache"))


if __name__ == "__main__":
    unittest.main()

# -*- coding: utf-8 -*-
import asyncio
import json
import os
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
import doubao_cli as dc


class FakeUI:
    def __init__(self):
        self.bot_id = "bot-test"
        self.calls = []

    async def send(self, text, conversation_id=None, deep_think=False):
        self.calls.append((text, conversation_id, deep_think))
        if text == "boom":
            raise dc.CliError("豆包返回错误 code=710022002 msg=当前服务访问频繁")
        return dc.SendResult(answer="echo:" + text, conversation_id=conversation_id or "cid-123", thinking="think", raw_event_count=2)


async def http_request(port, method, path, body=None, token=None):
    reader, writer = await asyncio.open_connection("127.0.0.1", port)
    payload = b"" if body is None else json.dumps(body, ensure_ascii=False).encode("utf-8")
    headers = [
        f"{method} {path} HTTP/1.1",
        f"Host: 127.0.0.1:{port}",
        "Connection: close",
    ]
    if body is not None:
        headers.append("Content-Type: application/json")
        headers.append(f"Content-Length: {len(payload)}")
    if token is not None:
        headers.append(f"Authorization: Bearer {token}")
    raw_req = ("\r\n".join(headers) + "\r\n\r\n").encode("utf-8") + payload
    writer.write(raw_req)
    await writer.drain()
    raw = await reader.read()
    writer.close()
    try:
        await writer.wait_closed()
    except Exception:
        pass
    head, _, resp_body = raw.partition(b"\r\n\r\n")
    status = int(head.split(b" ")[1])
    return status, json.loads(resp_body.decode("utf-8"))


class GatewayTests(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.old_home = os.environ.get("DOUBAO_CLI_HOME")
        os.environ["DOUBAO_CLI_HOME"] = self.tmp.name
        self.ui = FakeUI()
        self.token = "unit-test-token-1234567890"
        self.gate = {
            "token": self.token, "ui": self.ui, "lock": asyncio.Lock(),
            "sessions": {"version": 1, "current": None, "sessions": {}},
            "label": "fake-browser", "logged_in": True,
        }
        self.server = await asyncio.start_server(
            lambda r, w: dc.handle_gateway_client(r, w, self.gate), "127.0.0.1", 0,
        )
        self.port = self.server.sockets[0].getsockname()[1]

    async def asyncTearDown(self):
        self.server.close()
        await self.server.wait_closed()
        if self.old_home is None:
            os.environ.pop("DOUBAO_CLI_HOME", None)
        else:
            os.environ["DOUBAO_CLI_HOME"] = self.old_home
        self.tmp.cleanup()

    async def test_auth_health_and_chat_roundtrip(self):
        status, body = await http_request(self.port, "GET", "/health")
        self.assertEqual(status, 401)
        self.assertFalse(body["ok"])

        status, body = await http_request(self.port, "GET", "/health", token=self.token)
        self.assertEqual(status, 200)
        self.assertTrue(body["ok"])
        self.assertTrue(body["login"])
        self.assertFalse(body["busy"])

        status, body = await http_request(self.port, "POST", "/chat", {"text": "你好"}, token="wrong-token-xxxxxx")
        self.assertEqual(status, 401)
        self.assertEqual(self.ui.calls, [])

        status, body = await http_request(self.port, "POST", "/chat", {"text": "你好", "session": "esp32-01", "deep_think": True}, token=self.token)
        self.assertEqual(status, 200)
        self.assertTrue(body["ok"])
        self.assertEqual(body["answer"], "echo:你好")
        self.assertEqual(body["conversation_id"], "cid-123")
        self.assertNotIn("thinking", body)
        self.assertEqual(self.ui.calls[0], ("你好", None, True))

        status, body = await http_request(self.port, "POST", "/chat", {"text": "again", "session": "esp32-01", "include_thinking": True}, token=self.token)
        self.assertEqual(status, 200)
        self.assertEqual(body["answer"], "echo:again")
        self.assertEqual(body["thinking"], "think")
        self.assertEqual(self.ui.calls[1], ("again", "cid-123", False))

        status, body = await http_request(self.port, "POST", "/chat", {"text": "boom", "session": "esp32-01"}, token=self.token)
        self.assertEqual(status, 429)
        self.assertFalse(body["ok"])
        self.assertIn("710022002", body["error"])

        saved = dc.load_sessions()
        self.assertEqual(saved["sessions"]["esp32-01"]["conversation_id"], "cid-123")
        self.assertEqual(saved["sessions"]["esp32-01"]["deep_think"], False)

    async def test_validation_and_not_found(self):
        status, body = await http_request(self.port, "GET", "/nope", token=self.token)
        self.assertEqual(status, 404)
        status, body = await http_request(self.port, "POST", "/chat", {"text": ""}, token=self.token)
        self.assertEqual(status, 400)
        status, body = await http_request(self.port, "GET", "/chat", token=self.token)
        self.assertEqual(status, 405)
        status, body = await http_request(self.port, "POST", "/chat", {"text": "x", "session": "../evil name"}, token=self.token)
        self.assertEqual(status, 200)
        self.assertIn("_evil_name", self.gate["sessions"]["sessions"])


if __name__ == "__main__":
    unittest.main(verbosity=2)

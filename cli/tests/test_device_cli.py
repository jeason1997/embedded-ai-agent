"""Pure protocol tests. No virtual board, server, network or credentials."""

import io
import json
import sys
import unittest
from contextlib import redirect_stdout
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import device_cli


class DeviceAddressTests(unittest.TestCase):
    def test_device_lan_addresses(self):
        for ip in ("10.0.0.12", "172.16.1.1", "172.31.255.1", "192.168.0.8"):
            url = f"ws://{ip}:8080/ws"
            self.assertEqual(device_cli.device_url(url), url)

    def test_rejects_non_device_targets(self):
        for url in (
            "ws://127.0.0.1:8080/ws", "ws://localhost:8080/ws", "ws://api.example.org:8080/ws",
            "ws://172.32.0.1:8080/ws", "ws://192.168.1.999:8080/ws", "ws://169.254.1.1:8080/ws",
            "ws://192.168.1.9:8080/chat", "https://192.168.1.9:8080/ws", "ws://10.0.0.1:8080/ws?q=1",
            "ws://10.0.0.1@192.168.1.9:8080/ws", "ws://[::1]:8080/ws", "ws://10.0.0.1:8080/ws#x",
        ):
            with self.subTest(url=url), self.assertRaises(ValueError):
                device_cli.device_url(url)


class RequestTests(unittest.TestCase):
    def test_text_only(self):
        frame = json.loads(device_cli.text_frame("你好", "abc_1-2"))
        self.assertEqual(frame, {"type": "text", "text": "你好", "conversation_id": "abc_1-2", "tts": False})

    def test_image_is_only_a_reference(self):
        url = "https://example.invalid/图片.jpg"
        frame = json.loads(device_cli.text_frame("画面有什么？", "", url))
        self.assertEqual(frame["image_url"], url)

    def test_invalid_images(self):
        for url in ("file:///tmp/x", "http://example.invalid/x", "https://", "https://user@host/x",
                    "https://example.invalid/" + "图" * 256):
            with self.subTest(url=url), self.assertRaises(ValueError):
                device_cli.text_frame("描述图片", "", url)

    def test_text_and_serialized_frame_limits(self):
        device_cli.text_frame("文" * 600, "a" * 63)
        for message in ("", "  ", "nul\0", "文" * 601, "\x01" * 700):
            with self.subTest(length=len(message)), self.assertRaises(ValueError):
                device_cli.text_frame(message, "")

    def test_conversation_is_validated(self):
        for cid in ("abc/def", "a" * 64, "id\n", 23):
            with self.subTest(cid=cid), self.assertRaises(ValueError):
                device_cli.text_frame("hello", cid)


class ReplyTests(unittest.TestCase):
    def test_invalid_or_error_events_are_failures(self):
        for event in (b"pcm", "[]", "{}", "{", '{"type":"error","message":"busy"}'):
            with self.subTest(event=event), self.assertRaises(ValueError):
                device_cli.parse_event(event)

    def test_capability_check_requires_explicit_feature_support(self):
        info = {"type": "capabilities", "device": "board", "provider": "model", "text": True}
        device_cli.check_capabilities(info, "text")
        for unsupported in (info, dict(info, image=False), dict(info, image="true"),
                            dict(info, image=True, provider=""), {"type": "state"}):
            with self.subTest(info=unsupported), self.assertRaises(ValueError):
                device_cli.check_capabilities(unsupported, "text", "image")

    def test_stream_output_once_with_session_metadata(self):
        output = io.StringIO()
        with redirect_stdout(output):
            cid = device_cli.show_reply([
                {"type": "delta", "text": "A"},
                {"type": "delta", "text": "B"},
                {"type": "assistant", "conversation_id": "c_2", "text": "AB"},
                {"type": "state", "state": "idle"},
            ])
        self.assertEqual(cid, "c_2")
        self.assertEqual(output.getvalue(), "AB\n")

    def test_incomplete_or_empty_reply_is_an_error(self):
        for events in (
            [{"type": "assistant", "text": "abc"}],
            [{"type": "delta", "text": "abc"}, {"type": "state", "state": "idle"}],
            [{"type": "assistant"}, {"type": "state", "state": "idle"}],
        ):
            with self.subTest(events=events), redirect_stdout(io.StringIO()), self.assertRaises(ValueError):
                device_cli.show_reply(events)


if __name__ == "__main__":
    unittest.main()

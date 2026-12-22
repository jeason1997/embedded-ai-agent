# -*- coding: utf-8 -*-
import importlib.util
import json
import os
import random
import sys
import tempfile
import unittest
from unittest import mock

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
from direct import doubao_signer as ds  # noqa: E402
from direct import doubao_direct as dd  # noqa: E402


def load_mp():
    esp32 = os.path.join(ROOT, "direct", "esp32")
    if esp32 not in sys.path:
        sys.path.insert(0, esp32)
    path = os.path.join(esp32, "main.py")
    spec = importlib.util.spec_from_file_location("doubao_mp_main_for_test", path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def load_mp_signer():
    esp32 = os.path.join(ROOT, "direct", "esp32")
    if esp32 not in sys.path:
        sys.path.insert(0, esp32)
    path = os.path.join(esp32, "doubao_sign.py")
    spec = importlib.util.spec_from_file_location("doubao_esp32_sign_for_test", path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class SignerTests(unittest.TestCase):
    def test_fixed_vector(self):
        with mock.patch.object(ds.time, "time", return_value=1797900000.123):
            random.seed(20261222)
            out = ds.long_a_bogus("aid=497858&device_id=dev1&web_id=web1", '{"messages":[]}', {"now": 1797900000123})
        self.assertEqual(len(out), 176)
        self.assertEqual(out, "mXsRkqyEm2AbPVMG8CrxCGoRL85MriWytB4OufoRyoFNyqlcMQlcmbYvboqt4NI8Smssko1HRxUJYEVONuR0-I9pLmkfuEJRC4xcnS8L2HL0GskhrruwKEGEoJ4K0W4Y/QI7iBE1WUlxIoc3pNcsAlPmN5uEgekACx9DvMucTIJmIE==")

    def test_body_and_query_affect_signature(self):
        with mock.patch.object(ds.time, "time", return_value=1797900000.123):
            random.seed(7)
            a = ds.long_a_bogus("a=1", "body1", {"now": 1797900000123})
            random.seed(7)
            b = ds.long_a_bogus("a=1", "body2", {"now": 1797900000123})
            random.seed(7)
            c = ds.long_a_bogus("a=2", "body1", {"now": 1797900000123})
        self.assertNotEqual(a, b)
        self.assertNotEqual(a, c)
        self.assertGreaterEqual(len(a), 170)

    def test_canonical_url(self):
        clean, query = ds.canonical_url_and_query("https://www.doubao.com/samantha/chat/completion?b=2&a=1&a_bogus=old")
        self.assertEqual(clean, "https://www.doubao.com/samantha/chat/completion?b=2&a=1")
        self.assertEqual(query, "b=2&a=1")

    def test_request_parts(self):
        session = {"cookie": "sessionid=x; ttwid=y", "user_agent": ds.USER_AGENT,
                   "params": {"device_id": "d1", "web_id": "w1", "tea_uuid": "w1", "web_tab_id": "tab1", "fp": "verify_x", "msToken": ""}}
        body = dd.build_messages_body("你好", None, False, "verify_x")
        self.assertTrue(body["completion_option"]["need_create_conversation"])
        self.assertEqual(body["conversation_id"], "0")
        self.assertEqual(json.loads(body["messages"][0]["content"])["text"], "你好")
        url, body_json, headers = dd.build_signed_request(session, body, "pure")
        self.assertIn("/samantha/chat/completion?", url)
        self.assertIn("a_bogus=", url)
        self.assertEqual(headers["Cookie"], "sessionid=x; ttwid=y")
        self.assertIn("X-Flow-Trace", headers)
        self.assertEqual(json.loads(body_json)["ext"]["fp"], "verify_x")
        body2 = dd.build_messages_body("继续", "38427336493867522", True, "verify_x")
        self.assertFalse(body2["completion_option"]["need_create_conversation"])
        self.assertEqual(body2["conversation_id"], "38427336493867522")
        self.assertEqual(body2["ext"]["use_deep_think"], "1")
        url_b3, _, _ = dd.build_signed_request(session, body, "b3")
        self.assertNotIn("a_bogus=", url_b3)

    def test_samantha_sse_events(self):
        inner = {"conversation_id": "38427336493867522", "message": {"content_type": 2001, "content": json.dumps({"text": "你好"}, ensure_ascii=False)}}
        raw = json.dumps({"event_type": 2001, "event_data": json.dumps(inner, ensure_ascii=False)}, ensure_ascii=False)
        parsed = dd.parse_doubao_event(raw)
        self.assertEqual(dd.extract_text_from_event(parsed), ("你好", ""))
        self.assertEqual(dd.extract_conversation_id(parsed), "38427336493867522")
        inner_t = {"message": {"content_type": 2008, "content": json.dumps({"text": "思考中"}, ensure_ascii=False)}}
        parsed_t = dd.parse_doubao_event(json.dumps({"event_type": 2001, "event_data": json.dumps(inner_t, ensure_ascii=False)}, ensure_ascii=False))
        self.assertEqual(dd.extract_text_from_event(parsed_t), ("", "思考中"))


class MicroPythonPortTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.mp = load_mp()
        cls.sg = load_mp_signer()

    def test_signers_match(self):
        mp = self.sg
        fixed_ms = 1797900000123
        with mock.patch.object(ds.time, "time", return_value=1797900000.123):
            old_rand = mp._randbelow
            old_now = mp._now_ms
            try:
                mp._randbelow = random.randrange
                mp._now_ms = lambda: fixed_ms
                for q, b in [("", ""), ("aid=497858&device_id=dev1&web_id=web1", '{"messages":[]}'), ("x=1", "中文😀" * 20)]:
                    random.seed(42)
                    a = ds.long_a_bogus(q, b, {"now": fixed_ms})
                    random.seed(42)
                    c = mp.long_a_bogus(q, b, {"now": fixed_ms})
                    self.assertEqual(a, c)
            finally:
                mp._randbelow = old_rand
                mp._now_ms = old_now

    def test_bytes_of_matches(self):
        for s in ["", "abc", "中文", "😀 emoji", "a\x00b", "ÿ"]:
            self.assertEqual(self.sg.bytes_of(s), ds.bytes_of(s))

    def test_http_chunked_and_b3_path(self):
        mp = self.mp
        payload = b'data: {"event_type":2003,"event_data":"{}"}\n\n'
        chunked = ("%x\r\n" % len(payload)).encode() + payload + b"\r\n0\r\n\r\n"
        raw = b"HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nTransfer-Encoding: chunked\r\n\r\n" + chunked
        status, headers, body = mp._parse_http(raw)
        self.assertEqual(status, 200)
        self.assertEqual(body, payload)
        session = {"cookie": "sessionid=x", "params": {"device_id": "1", "web_id": "2", "tea_uuid": "2", "web_tab_id": "t", "fp": "f", "msToken": ""}}
        body_json = '{"x":1}'
        sg = self.sg
        old = sg.SIGN_METHOD
        try:
            sg.SIGN_METHOD = "b3"
            self.assertNotIn("a_bogus=", sg.build_path(session, body_json))
            sg.SIGN_METHOD = "pure"
            path = sg.build_path(session, body_json)
            self.assertIn("/samantha/chat/completion?", path)
            self.assertIn("&a_bogus=", path)
        finally:
            sg.SIGN_METHOD = old


if __name__ == "__main__":
    unittest.main(verbosity=2)

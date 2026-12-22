# -*- coding: utf-8 -*-
import os
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
import doubao_cli as dc


def patch_event(block_type, content):
    return {"message_id": "m1", "patch_op": [{
        "patch_object": 1, "patch_type": 1,
        "patch_value": {"content_block": [{"block_type": block_type, "block_id": "b1", "content": content}]},
    }]}


class ParserTests(unittest.TestCase):
    def test_ack_text_and_chunk_delta(self):
        st = dc.StreamState()
        dc.process_sse_event(st, "SSE_ACK", {"query_list": [], "ack_client_meta": {"conversation_id": "38427336493867522"}})
        self.assertEqual(st.conversation_id, "38427336493867522")
        a, t, c = dc.process_sse_event(st, "STREAM_CHUNK", patch_event(10000, {"text_block": {"text": "你好"}}))
        self.assertEqual((a, t, c), ("你好", "", ""))
        a, t, c = dc.process_sse_event(st, "CHUNK_DELTA", {"text": "，世界"})
        self.assertEqual(a, "，世界")
        self.assertEqual(dc.render_final(st), "你好，世界")
        self.assertEqual(dc.StreamState().conversation_id, None)

    def test_thinking_routing(self):
        st = dc.StreamState()
        dc.process_sse_event(st, "STREAM_CHUNK", patch_event(10040, {"thinking_block": {"text": "让我想想"}}))
        self.assertEqual(st.last_block_type, 10040)
        a, t, c = dc.process_sse_event(st, "CHUNK_DELTA", {"text": "……"})
        self.assertEqual((a, t, c), ("", "……", ""))
        dc.process_sse_event(st, "STREAM_CHUNK", patch_event(10000, {"text_block": {"text": "答案是 42"}}))
        a, t, c = dc.process_sse_event(st, "CHUNK_DELTA", {"text": "。"})
        self.assertEqual((a, t, c), ("。", "", ""))
        self.assertEqual(dc.render_final(st), "答案是 42。")
        self.assertEqual("".join(st.think_parts), "让我想想……")

    def test_code_block(self):
        st = dc.StreamState()
        a, t, c = dc.process_sse_event(st, "STREAM_CHUNK", patch_event(10050, {"code_block": {"code": "print('hi')", "language": "python"}}))
        self.assertEqual(c, "print('hi')")
        self.assertEqual(dc.render_final(st), "```python\nprint('hi')\n```")

    def test_full_snapshot_is_fallback_only(self):
        st = dc.StreamState()
        dc.process_sse_event(st, "FULL_MSG_NOTIFY", {"message": {"content_block": [
            {"block_type": 10000, "content": {"text_block": {"text": "完整回答"}}}]}})
        self.assertEqual(st.answer_parts, [])
        self.assertEqual(dc.render_final(st), "完整回答")

    def test_stream_error(self):
        st = dc.StreamState()
        dc.process_sse_event(st, "STREAM_ERROR", {"error_code": 710022004, "error_msg": "rate limited", "extra": {"decision": "{\"type\":\"verify\"}"}})
        self.assertEqual(st.error[0], 710022004)
        msg = dc.describe_error(*st.error)
        self.assertIn("710022004", msg)
        self.assertIn("人机验证", msg)

    def test_non_sse_json_error(self):
        st = dc.StreamState()
        dc.process_sse_event(st, "NON_SSE_RESPONSE", {"code": 700012, "msg": "login required"})
        self.assertEqual(st.error[0], 700012)
        self.assertIn("login required", st.error[1])

    def test_patch_object_102_raw_json(self):
        st = dc.StreamState()
        ev = {"patch_op": [{"patch_object": 102, "patch_value": {"content": "{\"text\":\"raw-text\"}"}}]}
        a, t, c = dc.process_sse_event(st, "STREAM_CHUNK", ev)
        self.assertEqual(a, "raw-text")

    def test_payload_new_and_continue(self):
        p1 = dc.build_payload("你好", None, dc.DEFAULT_BOT_ID, True, "verify_fp")
        self.assertTrue(p1["option"]["need_create_conversation"])
        self.assertEqual(p1["option"]["need_deep_think"], 1)
        self.assertEqual(p1["ext"]["use_deep_think"], "1")
        self.assertTrue(p1["client_meta"]["local_conversation_id"].startswith("local_"))
        self.assertEqual(p1["client_meta"]["conversation_id"], "")
        self.assertEqual(p1["ext"]["fp"], "verify_fp")
        p2 = dc.build_payload("继续", "123456789", dc.DEFAULT_BOT_ID, False, "fp")
        self.assertFalse(p2["option"]["need_create_conversation"])
        self.assertEqual(p2["client_meta"]["conversation_id"], "123456789")
        self.assertEqual(p2["client_meta"]["local_conversation_id"], "")
        self.assertEqual(p2["option"]["need_deep_think"], 0)
        self.assertEqual(p2["ext"]["sub_conv_firstmet_type"], "0")
        self.assertEqual(p2["client_meta"]["bot_id"], dc.DEFAULT_BOT_ID)
        json_text = __import__("json").dumps({"a": p1, "b": p2}, ensure_ascii=False)
        self.assertIn("继续", json_text)

    def test_query_params(self):
        q = dc.build_query_params({"device_id": "d", "web_id": "w", "fp": "f"})
        self.assertEqual(q["aid"], "497858")
        self.assertEqual(q["pc_version"], "3.50.7")
        self.assertEqual(q["samantha_web"], "1")
        self.assertEqual(q["use-olympus-account"], "1")
        self.assertNotIn("a_bogus", q)  # 由页面 hook 追加，不能自己伪造


if __name__ == "__main__":
    unittest.main(verbosity=2)

#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""PC-side validation client for the *direct* (no browser, no gateway) protocol.

Reads a session file exported by `python doubao_cli.py export-session`, signs a
request to `https://www.doubao.com/samantha/chat/completion` locally with the
pure-Python a_bogus signer, and prints the answer.  The same protocol/signing
logic is what the ESP32 MicroPython firmware in this folder implements.

Usage:
  python doubao_direct.py doubao_session.json "你好"
  python doubao_direct.py doubao_session.json --method b3 "你好"
  python doubao_direct.py doubao_session.json --conversation 384273... "继续"
"""
from __future__ import annotations

import argparse
import json
import os
import ssl
import sys
import time
import urllib.error
import urllib.request
import uuid
from pathlib import Path

HERE = os.path.dirname(os.path.abspath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)
import doubao_signer as signer  # noqa: E402

API_BASE = "https://www.doubao.com"
DEFAULT_BOT_ID = "7338286299411103781"


def _trace_header() -> str:
    return json.dumps({"trace_id": uuid.uuid4().hex, "span_id": uuid.uuid4().hex}, separators=(",", ":"))


def build_headers(session: dict, body_json: str) -> dict:
    ua = session.get("user_agent") or signer.USER_AGENT
    return {
        "Content-Type": "application/json",
        "Accept": "text/event-stream",
        "agw-js-conv": "str",
        "Cookie": session.get("cookie", ""),
        "Origin": "https://www.doubao.com",
        "Referer": "https://www.doubao.com/chat/",
        "User-Agent": ua,
        "X-Flow-Trace": _trace_header(),
    }


def build_messages_body(text: str, conversation_id: str | None, deep_think: bool, fp: str) -> dict:
    need_create = not conversation_id or conversation_id == "0"
    ext = {"fp": fp or ""}
    if deep_think:
        ext["use_deep_think"] = "1"
    return {
        "bot_id": DEFAULT_BOT_ID,
        "completion_option": {
            "is_regen": False,
            "with_suggest": False,
            "need_create_conversation": need_create,
            "launch_stage": 1,
            "use_auto_cot": False,
            "use_deep_think": bool(deep_think),
        },
        "conversation_id": conversation_id if not need_create else "0",
        "local_conversation_id": f"local_{uuid.uuid4().int % 10000000000000000}",
        "local_message_id": str(uuid.uuid4()),
        "messages": [{
            "content": json.dumps({"text": text}, ensure_ascii=False),
            "content_type": 2001,
            "attachments": [],
            "references": [],
        }],
        "ext": ext,
    }


def _maybe_json(v):
    if isinstance(v, str):
        s = v.strip()
        if s[:1] in "{[":
            try:
                return json.loads(s)
            except Exception:
                return v
    return v


def parse_doubao_event(raw_data: str) -> dict:
    """Parse one SSE `data:` payload from /samantha/chat/completion."""
    outer = _maybe_json(raw_data)
    if not isinstance(outer, dict):
        return {"event_type": None, "data": {}, "raw": raw_data}
    event_type = outer.get("event_type")
    raw_event_data = outer.get("event_data", "")
    inner = _maybe_json(raw_event_data) if raw_event_data else {}
    if not isinstance(inner, dict):
        inner = {}
    return {"event_type": event_type, "data": inner, "raw": outer}


def extract_text_from_event(parsed: dict) -> tuple[str, str]:
    """Return (answer_delta, thinking_delta) from a parsed /samantha event."""
    if not parsed:
        return "", ""
    if parsed.get("event_type") != 2001:
        return "", ""
    data = parsed.get("data", {})
    message = data.get("message", {}) if isinstance(data, dict) else {}
    if not isinstance(message, dict):
        return "", ""
    content_type = message.get("content_type")
    if content_type in (10000, 2001, 2008, 2071):
        raw_content = message.get("content", "")
        if isinstance(raw_content, str) and raw_content:
            content = _maybe_json(raw_content)
            if isinstance(content, dict):
                text = content.get("text", "") or ""
                thinking = content.get("thinking", "") or content.get("reasoning_content", "") or ""
                if content_type == 2008 and not thinking:
                    thinking = text
                    text = ""
                return (text if isinstance(text, str) else ""), (thinking if isinstance(thinking, str) else "")
            return raw_content, ""
        if isinstance(raw_content, dict):
            text = raw_content.get("text", "") or ""
            thinking = raw_content.get("thinking", "") or raw_content.get("reasoning_content", "") or ""
            if content_type == 2008 and not thinking:
                thinking = text
                text = ""
            return (text if isinstance(text, str) else ""), (thinking if isinstance(thinking, str) else "")
    return "", ""


def extract_conversation_id(parsed: dict) -> str:
    data = parsed.get("data", {}) if parsed else {}
    if isinstance(data, dict):
        cid = data.get("conversation_id")
        if cid:
            return str(cid)
    return ""


def build_signed_request(session: dict, body: dict, method: str = "pure") -> tuple[str, str, dict]:
    """Return (url, body_json, headers)."""
    params_in = session.get("params") or {}
    ms_token = params_in.get("msToken") or ""
    if not ms_token:
        jar = session.get("cookies") or {}
        ms_token = jar.get("msToken") or ""
    params = signer.build_url_params(
        device_id=params_in.get("device_id", ""),
        web_id=params_in.get("web_id", ""),
        tea_uuid=params_in.get("tea_uuid", "") or params_in.get("web_id", ""),
        web_tab_id=params_in.get("web_tab_id", "") or str(uuid.uuid4()),
        ms_token=ms_token or signer.fake_mstoken(),
        pc_version=params_in.get("pc_version") or "3.17.3",
    )
    body_json = json.dumps(body, ensure_ascii=False, separators=(",", ":"))
    ua = session.get("user_agent") or signer.USER_AGENT
    base = API_BASE + "/samantha/chat/completion"
    if method == "pure":
        url, _ab = signer.sign_url(base, params, body_json, user_agent=ua)
    elif method == "b3":
        url = base + "?" + signer.urlencode(params)
    else:
        raise ValueError("method must be pure or b3")
    return url, body_json, build_headers(session, body_json)


def chat_once(session: dict, text: str, conversation_id: str | None = None,
              deep_think: bool = False, method: str = "pure", timeout: float = 180.0,
              raw: bool = False) -> tuple[str, str, str]:
    """Send one message. Returns (answer, thinking, conversation_id)."""
    fp = (session.get("params") or {}).get("fp", "")
    body = build_messages_body(text, conversation_id, deep_think, fp)
    url, body_json, headers = build_signed_request(session, body, method)
    req = urllib.request.Request(url, data=body_json.encode("utf-8"), headers=headers, method="POST")
    ctx = ssl.create_default_context()

    full_text = ""
    full_thinking = ""
    conv_id = conversation_id or "0"
    try:
        resp = urllib.request.urlopen(req, timeout=timeout, context=ctx)
    except urllib.error.HTTPError as e:
        body_text = e.read().decode("utf-8", errors="replace")
        raise RuntimeError(f"HTTP {e.code}: {body_text[:800]}")
    except Exception as e:
        raise RuntimeError(f"request failed: {type(e).__name__}: {e}")

    try:
        ctype = resp.headers.get("Content-Type", "")
        if raw:
            print(f"[direct] HTTP {resp.status} content-type={ctype} url_path=/samantha/chat/completion", file=sys.stderr)
        buf = ""
        while True:
            chunk = resp.read(4096)
            if not chunk:
                break
            buf += chunk.decode("utf-8", errors="replace")
            while "\n" in buf:
                line, buf = buf.split("\n", 1)
                line = line.strip()
                if not line:
                    continue
                if raw:
                    print(f"[line] {line[:500]}", file=sys.stderr)
                if line.startswith("data:"):
                    raw_data = line[5:].strip()
                    if raw_data in ("", "[DONE]"):
                        continue
                    parsed = parse_doubao_event(raw_data)
                    if parsed.get("event_type") is None and not parsed.get("data"):
                        continue
                    if parsed.get("event_type") == 2005:
                        inner = parsed.get("data") or {}
                        detail = inner.get("error_detail") if isinstance(inner.get("error_detail"), dict) else {}
                        code = detail.get("code", inner.get("code", inner.get("error_code")))
                        msg = detail.get("message") or inner.get("message") or inner.get("msg") or "unknown stream error"
                        raise RuntimeError(f"doubao stream error: code={code} msg={msg} raw={json.dumps(inner, ensure_ascii=False)[:500]}")
                    text_delta, think_delta = extract_text_from_event(parsed)
                    if think_delta:
                        full_thinking += think_delta
                    if text_delta:
                        full_text += text_delta
                        print(text_delta, end="", flush=True)
                    cid = extract_conversation_id(parsed)
                    if cid and cid != "0":
                        conv_id = cid
                    if parsed.get("event_type") == 2003:
                        break
                elif not line.startswith(("event:", "id:", ":", "retry:")):
                    # Non-SSE JSON error (e.g. expired login / risk control)
                    try:
                        obj = json.loads(line)
                        if isinstance(obj, dict) and ("code" in obj or "error_code" in obj or "msg" in obj or "message" in obj):
                            code = obj.get("error_code", obj.get("code"))
                            msg = obj.get("error_msg") or obj.get("msg") or obj.get("message")
                            raise RuntimeError(f"doubao error: code={code} msg={msg}")
                    except json.JSONDecodeError:
                        pass
    finally:
        resp.close()
    sys.stdout.write("\n")
    sys.stdout.flush()
    return full_text, full_thinking, conv_id


def main() -> int:
    ap = argparse.ArgumentParser(description="PC-side direct Doubao client (no browser/gateway) for validating cookie + pure a_bogus signing.")
    ap.add_argument("session", help="session JSON exported by `python doubao_cli.py export-session -o doubao_session.json`")
    ap.add_argument("prompt", nargs="*", help="message to send")
    ap.add_argument("--conversation", default=None, help="existing conversation_id; omit to create a new conversation")
    ap.add_argument("--deep-think", action="store_true")
    ap.add_argument("--method", choices=["pure", "b3"], default="pure", help="pure = local a_bogus; b3 = legacy x-flow-trace no-a_bogus fallback")
    ap.add_argument("--timeout", type=float, default=180.0)
    ap.add_argument("--raw", action="store_true")
    args = ap.parse_args()
    if not args.prompt:
        ap.error("prompt is required (this validation client is single-shot)")
    try:
        session = json.loads(Path(args.session).read_text(encoding="utf-8"))
        text = " ".join(args.prompt).strip()
        answer, thinking, cid = chat_once(session, text, args.conversation, args.deep_think, args.method, args.timeout, args.raw)
        print(f"[direct] conversation_id={cid} answer_chars={len(answer)} thinking_chars={len(thinking)}", file=sys.stderr)
        return 0 if answer else 1
    except Exception as e:
        print(f"[direct error] {e}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())

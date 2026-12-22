#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Doubao Web: a small self-hosted web chat front-end for the direct Doubao client.

Run:
    python -X utf8 doubao-web/server.py
Then open http://127.0.0.1:8765/ in a browser.

The UI is adapted from the single-file front-end of F:\\Codex\\ESP32-Agent
(web/index.html); the backend uses the session/direct-signing code already
validated in doubao-cli/direct.
"""
from __future__ import annotations

import argparse
import json
import os
import re
import ssl
import sys
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
import uuid
import webbrowser
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

import requests
from websockets.sync.client import connect as ws_connect

ROOT = Path(__file__).resolve().parent
WORKSPACE = ROOT.parent
VENDOR = ROOT / "vendor"
DIRECT = WORKSPACE / "doubao-cli" / "direct"
CLI_DIRECT = WORKSPACE / "cli" / "direct"
if VENDOR.exists():
    sys.path.insert(0, str(VENDOR))
if DIRECT.exists():
    sys.path.append(str(DIRECT))
if CLI_DIRECT.exists():
    sys.path.append(str(CLI_DIRECT))
import doubao_direct as dd  # noqa: E402
import doubao_signer as signer  # noqa: E402

DATA_DIR = ROOT / "data"
STORE_FILE = DATA_DIR / "store.json"
CONV_DIR = DATA_DIR / "conversations"
INDEX_FILE = DATA_DIR / "index.json"
STATIC_DIR = ROOT / "static"
STORE_LOCK = threading.RLock()
SESSION_LOCK = threading.RLock()
SESSION = {}
SESSION_PATH = None


# ---------------------------------------------------------------------------
# session / storage
# ---------------------------------------------------------------------------
def load_session(path: str | None = None) -> dict:
    global SESSION, SESSION_PATH
    p = Path(path) if path else Path(os.environ.get("DOUBAO_SESSION", WORKSPACE / "doubao-research" / "har_session.json"))
    with SESSION_LOCK:
        SESSION_PATH = p
        if not p.exists():
            raise FileNotFoundError(f"session file not found: {p}")
        data = json.loads(p.read_text(encoding="utf-8"))
        if not data.get("cookie") or not data.get("params"):
            raise ValueError(f"invalid session file (cookie/params missing): {p}")
        SESSION = data
        return data


def get_session() -> dict:
    with SESSION_LOCK:
        if not SESSION:
            load_session()
        return SESSION


def _conv_path(cid: str) -> Path:
    safe = re.sub(r"[^A-Za-z0-9_-]", "_", str(cid))
    return CONV_DIR / (safe + ".jsonl")


def load_index() -> dict:
    DATA_DIR.mkdir(parents=True, exist_ok=True)
    if INDEX_FILE.exists():
        try:
            data = json.loads(INDEX_FILE.read_text(encoding="utf-8"))
            if isinstance(data, dict) and isinstance(data.get("conversations"), list):
                return data
        except Exception:
            pass
    return {"conversations": []}


def save_index(index: dict) -> None:
    DATA_DIR.mkdir(parents=True, exist_ok=True)
    tmp = INDEX_FILE.with_suffix(".tmp")
    tmp.write_text(json.dumps(index, ensure_ascii=False, separators=(",", ":")), encoding="utf-8")
    os.replace(tmp, INDEX_FILE)


def find_meta(index: dict, cid: str) -> dict | None:
    for c in index["conversations"]:
        if c.get("id") == cid:
            return c
    return None


def migrate_legacy_store() -> None:
    """Convert the old single-file store.json into per-conversation JSONL files.

    Messages live one JSON object per line, so history pages can be read without
    loading a large conversation into memory.
    """
    if INDEX_FILE.exists() or not STORE_FILE.exists():
        return
    try:
        old = json.loads(STORE_FILE.read_text(encoding="utf-8"))
    except Exception:
        return
    idx = []
    CONV_DIR.mkdir(parents=True, exist_ok=True)
    for c in old.get("conversations", []) or []:
        cid = str(c.get("id") or "")
        if not cid:
            continue
        msgs = c.get("messages") or []
        with open(_conv_path(cid), "w", encoding="utf-8") as f:
            for m in msgs:
                f.write(json.dumps(m, ensure_ascii=False, separators=(",", ":")) + "\n")
        preview = ""
        for m in reversed(msgs):
            if m.get("content"):
                preview = str(m.get("content"))[:80]
                break
        idx.append({"id": cid, "title": c.get("title", "新对话"), "created": c.get("created", time.time()),
                    "updated": c.get("updated", time.time()), "preview": preview, "count": len(msgs)})
    save_index({"conversations": idx})
    try:
        os.replace(STORE_FILE, DATA_DIR / "store.legacy.json")
    except Exception:
        pass


def append_conversation(cid: str, title: str, new_messages: list[dict]) -> None:
    """Append messages to one conversation and update its index metadata."""
    if not cid or not new_messages:
        return
    with STORE_LOCK:
        migrate_legacy_store()
        CONV_DIR.mkdir(parents=True, exist_ok=True)
        index = load_index()
        meta = find_meta(index, cid)
        now = time.time()
        p = _conv_path(cid)
        if not meta:
            meta = {"id": cid, "title": title or "新对话", "created": now, "updated": now, "preview": "", "count": 0}
            index["conversations"].append(meta)
        if title and meta.get("title") in ("", "新对话"):
            meta["title"] = title
        with open(p, "a", encoding="utf-8") as f:
            for m in new_messages:
                f.write(json.dumps(m, ensure_ascii=False, separators=(",", ":")) + "\n")
        meta["count"] = int(meta.get("count", 0)) + len(new_messages)
        meta["updated"] = now
        for m in reversed(new_messages):
            if m.get("content"):
                meta["preview"] = str(m.get("content"))[:80]
                break
        save_index(index)


def read_message_page(cid: str, limit: int = 30, before: int | None = None) -> dict | None:
    """Read only the requested slice of messages (O(page), not O(conversation))."""
    limit = max(1, min(int(limit), 80))
    with STORE_LOCK:
        migrate_legacy_store()
        index = load_index()
        meta = find_meta(index, cid)
    if not meta:
        return None
    p = _conv_path(cid)
    if not p.exists():
        return None
    total = int(meta.get("count", 0))
    end = total if before is None else max(0, min(int(before), total))
    start = max(0, end - limit)
    messages = []
    with open(p, encoding="utf-8") as f:
        for i, line in enumerate(f):
            if i >= end:
                break
            if i < start:
                continue
            try:
                m = json.loads(line)
            except Exception:
                continue
            m["index"] = i
            messages.append(m)
    return {"conversation": {"id": cid, "title": meta.get("title", "新对话")}, "messages": messages,
            "total": total, "has_more": start > 0, "next_before": start}


def make_title(text: str) -> str:
    t = " ".join((text or "").split())
    return (t[:28] + "…") if len(t) > 28 else (t or "新对话")


def is_image_prompt(text: str) -> bool:
    """Detect drawing requests so the UI needs no visible skill selector."""
    s = (text or "").strip()
    if not s:
        return False
    if re.match(r"^(请|帮我|给我|麻烦|可以)?\s*(画(?![家作过画风])|绘制|涂鸦)", s):
        return True
    if re.search(r"(画一|画个|画张|画幅|画只|画下|画我|画一幅|画一张|画一只|绘制|生成一张图|生成图片|生成一幅图|生成图|像素画)", s):
        return True
    if re.search(r"(生成|创作|做|来).{0,20}(图片|图像|插画|照片|海报|头像|壁纸|表情包|logo)", s, re.I):
        return True
    if re.match(r"^(draw|paint|generate|create|make)\b[\s\S]*\b(image|picture|photo|drawing|illustration|art|logo|wallpaper|cat|dog|portrait|landscape)\b", s, re.I):
        return True
    return False


# ---------------------------------------------------------------------------
# Doubao image helpers
# ---------------------------------------------------------------------------
def build_image_body(prompt: str, ratio: str, fp: str) -> dict:
    skill = {"skill_type": 3, "skill_type_no_default": 3, "skill_id": "3", "skill_id_no_default": "3"}
    input_skill = json.dumps({"skill_id": "3", "skill_type": 3}, ensure_ascii=False, separators=(",", ":"))
    content_obj = {"text": prompt, "ratio": ratio}
    return {
        "bot_id": dd.DEFAULT_BOT_ID,
        "completion_option": {
            "is_regen": False,
            "with_suggest": False,
            "need_create_conversation": True,
            "launch_stage": 1,
            "action_bar_skill_id": 3,
            "enable_commerce_credit": True,
        },
        "conversation_id": "0",
        "local_conversation_id": f"local_{uuid.uuid4().int % 10000000000000000}",
        "local_message_id": str(uuid.uuid4()),
        "messages": [{
            "content": json.dumps(content_obj, ensure_ascii=False, separators=(",", ":")),
            "content_type": 2009,
            "attachments": [],
            "references": [],
            "skill": skill,
            "ext": {"fp": fp, "input_skill": input_skill},
        }],
        "ext": {"fp": fp},
    }


def _image_url_from_image_info(image_info: dict) -> str:
    for key in ("image_ori_raw", "image_raw", "image_ori", "image_thumb", "image_preview"):
        obj = image_info.get(key)
        if isinstance(obj, dict) and obj.get("url"):
            return obj["url"]
    return image_info.get("image_url") or ""


def extract_image_urls_from_event(parsed: dict) -> list[str]:
    if not parsed:
        return []
    if parsed.get("event_type") != 2001:
        return []
    data = parsed.get("data", {}) or {}
    message = data.get("message", {}) or {}
    urls: list[str] = []

    def add_creation(creation):
        image_info = (creation or {}).get("image", {}) or {}
        if image_info.get("status") not in (None, 2):
            return
        url = _image_url_from_image_info(image_info)
        if url and url not in urls:
            urls.append(url)

    blocks = message.get("content_block") or message.get("content_blocks") or message.get("content_blocks_v2") or []
    for block in blocks:
        if block.get("block_type") != 2074:
            continue
        creation_block = (block.get("content", {}) or {}).get("creation_block", {}) or {}
        for creation in creation_block.get("creations", []) or []:
            add_creation(creation)
    if urls:
        return urls

    if message.get("content_type") == 2074:
        raw = message.get("content", "")
        try:
            content = json.loads(raw) if isinstance(raw, str) else raw
        except Exception:
            return []
        if isinstance(content, dict):
            for creation in content.get("creations", []) or []:
                add_creation(creation)
    return urls


def _im_headers(session: dict) -> dict:
    p = session.get("params") or {}
    q = urllib.parse.urlencode({
        "version_code": "20800", "language": "zh", "device_platform": "web", "aid": "497858",
        "real_aid": "497858", "pkg_type": "release_version", "device_id": p.get("device_id", ""),
        "pc_version": "3.17.3", "web_id": p.get("web_id", ""), "tea_uuid": p.get("tea_uuid", ""),
        "region": "CN", "sys_region": "CN", "samantha_web": "1", "web_platform": "browser",
        "use-olympus-account": "1", "web_tab_id": p.get("web_tab_id", "") or str(uuid.uuid4()),
    })
    return {
        "User-Agent": session.get("user_agent") or signer.USER_AGENT,
        "Accept": "application/json, text/plain, */*",
        "Content-Type": "application/json; encoding=utf-8",
        "Origin": "https://www.doubao.com",
        "Referer": "https://www.doubao.com/chat/",
        "agw-js-conv": "str",
        "Cookie": session.get("cookie", ""),
    }, q


def delete_remote_conversation(cid: str) -> bool:
    """Best-effort delete of the conversation on Doubao too."""
    if not cid:
        return True
    try:
        session = get_session()
        headers, q = _im_headers(session)
        body = {
            "cmd": 4171,
            "uplink_body": {"batch_delete_user_conversation_uplink_body": {
                "conversation_id": [cid], "delete_all": False, "conversation_type": 3}},
            "sequence_id": str(uuid.uuid4()), "channel": 2, "version": "1",
        }
        req = urllib.request.Request(
            "https://www.doubao.com/im/conversation/batch_del_user_conv?" + q,
            data=json.dumps(body, ensure_ascii=False, separators=(",", ":")).encode("utf-8"),
            headers=headers, method="POST")
        with urllib.request.urlopen(req, timeout=20, context=ssl.create_default_context()) as r:
            obj = json.loads(r.read().decode("utf-8", "replace"))
        return obj.get("status_code") == 0
    except Exception as e:
        print(f"[delete warning] {cid}: {e}", file=sys.stderr)
        return False


# ---------------------------------------------------------------------------
# Doubao web TTS (voicegenie WebSocket) — no browser/local speech APIs
# ---------------------------------------------------------------------------
def _im_message_text(m: dict) -> str:
    """Best-effort readable text from an IM message (for matching a reply)."""
    raw = m.get("content")
    if not raw:
        return ""
    try:
        obj = json.loads(raw) if isinstance(raw, str) else raw
    except Exception:
        return str(raw) if isinstance(raw, str) else ""
    if isinstance(obj, dict):
        t = obj.get("text")
        if isinstance(t, str):
            return t
    out = []
    def walk(o):
        if isinstance(o, dict):
            for k, v in o.items():
                if k in ("text", "content") and isinstance(v, str):
                    out.append(v)
                elif isinstance(v, (dict, list)):
                    walk(v)
        elif isinstance(o, list):
            for v in o:
                walk(v)
    walk(obj)
    return "".join(out)


def fetch_im_messages(cid: str) -> list[dict]:
    session = get_session()
    headers, q = _im_headers(session)
    body = {"cmd": 3100, "uplink_body": {"pull_singe_chain_uplink_body": {
        "conversation_id": cid, "anchor_index": 9007199254740991, "conversation_type": 3,
        "direction": 1, "limit": 30, "ext": {}, "filter": {"index_list": []}}},
        "sequence_id": str(uuid.uuid4()), "channel": 2, "version": "1"}
    req = urllib.request.Request(
        "https://www.doubao.com/im/chain/single?" + q,
        data=json.dumps(body, ensure_ascii=False, separators=(",", ":")).encode("utf-8"),
        headers=headers, method="POST")
    with urllib.request.urlopen(req, timeout=25, context=ssl.create_default_context()) as r:
        obj = json.loads(r.read().decode("utf-8", "replace"))
    found: dict[str, dict] = {}
    def walk(o):
        if isinstance(o, dict):
            if "message_id" in o and "content" in o and "index_in_conv" in o:
                found.setdefault(str(o.get("message_id")), o)
            for v in o.values():
                walk(v)
        elif isinstance(o, list):
            for v in o:
                walk(v)
    walk(obj.get("downlink_body"))
    return sorted(found.values(), key=lambda x: int(x.get("index_in_conv", 0)))


def _tts_payload(cid: str, msgs: list[dict], hint: str = "") -> dict:
    assistants = [m for m in msgs if str(m.get("user_type")) == "2"]
    if not assistants:
        raise RuntimeError("conversation has no assistant message for TTS")
    chosen = None
    hint = (hint or "").strip()
    if hint:
        hp = hint[:50]
        # Prefer a message whose readable text matches the clicked reply.
        for m in reversed(assistants):
            mt = _im_message_text(m).strip()
            if mt and (mt == hint or mt.startswith(hp) or hint.startswith(mt[:50])):
                chosen = m
                break
    if chosen is None:
        chosen = assistants[-1]
    ai = int(chosen.get("index_in_conv", 0))
    users = [m for m in msgs if str(m.get("user_type")) == "1" and int(m.get("index_in_conv", 0)) < ai]
    if not users:
        raise RuntimeError("no user message paired with assistant reply")
    user = users[-1]
    uid = str(chosen.get("receiver_id") or user.get("receiver_id") or "")
    sid = str(chosen.get("section_id") or user.get("section_id") or "")
    qlm = str(user.get("local_message_id") or chosen.get("local_message_id") or "")
    bot_id = str(chosen.get("sender_id") or dd.DEFAULT_BOT_ID)
    extra_json = json.dumps({"post_process": {"pitch": 0, "speech_rate": 1}, "music_ext_for_tts": "",
                             "query_local_message_id": qlm, "section_id": sid, "network_level": 8},
                            separators=(",", ":"))
    return {
        "business": 1, "conversation_id": cid,
        "chat": {"bot_id": bot_id, "conversation_id": cid, "question_id": str(user.get("message_id")),
                 "message_id": str(chosen.get("message_id")), "uid": uid, "new_conversation": False,
                 "enable_toast_reading": "true", "extra": {"query_local_message_id": qlm},
                 "section_id": sid, "query_local_message_id": qlm},
        "request_type": 4, "enable_text_reading": True, "interrupt_type": 0, "query_mode": 2,
        "tts": {"speaker": "zh_female_taozi_conversation_v4_wvae_bigtts",
                "audio_config": {"bit_rate": 32000, "format": "ogg_opus", "sample_rate": 24000},
                "extra": {"query_local_message_id": qlm, "post_process": {"pitch": 0, "speech_rate": 1}}},
        "extra": {"enable_toast_reading": "true", "uid": uid, "section_id": sid, "query_local_message_id": qlm,
                  "enable_text_simple_report": True, "enable_section_report": True, "enable_card_simple_report": True,
                  "enable_image_asr_ctx": True, "disable_markdown_filter": True, "enable_asr_audio_context": False,
                  "is_server_error_retry": False, "extra": extra_json},
    }


def _pb_varint(n: int) -> bytes:
    out = bytearray()
    while True:
        b = n & 0x7f; n >>= 7
        if n:
            out.append(b | 0x80)
        else:
            out.append(b); return bytes(out)


def _pb_field(num: int, data: str | bytes) -> bytes:
    if isinstance(data, str):
        data = data.encode("utf-8")
    return _pb_varint((num << 3) | 2) + _pb_varint(len(data)) + data


def _vg_envelope(event: str, payload: str = "{}", session_id: str | None = None) -> bytes:
    b = _pb_field(2, "GOqQpfo1fO7slHv8") + _pb_field(3, "VoiceGenie") + _pb_field(5, event) + _pb_field(6, payload)
    if session_id:
        b += _pb_field(8, session_id)
    return b


def _pb_read_varint(b: bytes, i: int):
    v = 0; shift = 0
    while i < len(b):
        x = b[i]; i += 1; v |= (x & 0x7f) << shift
        if not (x & 0x80):
            return v, i
        shift += 7
    raise ValueError("truncated varint")


def _vg_parse(b: bytes) -> dict:
    out: dict = {}; i = 0
    while i < len(b):
        k, i = _pb_read_varint(b, i); num = k >> 3; wt = k & 7
        if wt == 0:
            v, i = _pb_read_varint(b, i)
        elif wt == 2:
            ln, i = _pb_read_varint(b, i); v = b[i:i + ln]; i += ln
        elif wt == 1:
            v = b[i:i + 8]; i += 8
        elif wt == 5:
            v = b[i:i + 4]; i += 4
        else:
            raise ValueError(f"bad protobuf wire type {wt}")
        out.setdefault(num, []).append(v)
    return out


def doubao_tts(cid: str, hint: str = "") -> bytes:
    """Fetch a real Doubao streamed TTS reply (ogg/opus) for a conversation reply."""
    msgs = fetch_im_messages(cid)
    payload = _tts_payload(cid, msgs, hint)
    payload_js = json.dumps(payload, ensure_ascii=False, separators=(",", ":"))
    session = get_session()
    p = session.get("params") or {}
    q = urllib.parse.urlencode([
        ("api_app_key", "GOqQpfo1fO7slHv8"), ("namespace", "VoiceGenie"), ("version_code", "20800"),
        ("language", "zh"), ("device_platform", "web"), ("pkg_type", "release_version"), ("pc_version", "3.51.0"),
        ("region", "CN"), ("sys_region", "CN"), ("samantha_web", "1"), ("use-olympus-account", "1"),
        ("doubao_device_platform", "web"), ("aid", "497858"), ("os", "windows"), ("real_aid", "497858"),
        ("doubao_pc_version", "3.51.0"), ("web_id", p.get("web_id") or p.get("tea_uuid") or ""),
        ("tea_uuid", p.get("tea_uuid") or p.get("web_id") or ""), ("web_platform", "browser"),
        ("web_tab_id", p.get("web_tab_id") or str(uuid.uuid4())),
    ])
    url = "wss://frontier-audio-web-ws.doubao.com/api/v2/sami/voicegenie?" + q
    audio = bytearray()
    sid = None
    ws = None
    try:
        ws = ws_connect(url, additional_headers={"Cookie": session.get("cookie", ""),
                                                  "User-Agent": session.get("user_agent") or signer.USER_AGENT,
                                                  "Origin": "https://www.doubao.com"}, open_timeout=20)
        ws.send(_vg_envelope("StartTask"))
        deadline = time.time() + 15
        while time.time() < deadline:
            f = _vg_parse(ws.recv(timeout=5))
            ev = f.get(4, [b""])[0].decode("utf-8", "replace")
            if f.get(1):
                sid = f[1][0].decode("utf-8", "replace")
            if ev == "TaskStarted":
                break
        if not sid:
            raise RuntimeError("voicegenie did not return a session id")
        ws.send(_vg_envelope("StartSession", payload_js, sid))
        ws.send(_vg_envelope("StartTTS", payload_js, sid))
        last_audio = time.time()
        start = time.time()
        terminal = False
        while time.time() - start < 90 and (time.time() - last_audio < 2.5 or terminal is False and time.time() - start < 1):
            try:
                data = ws.recv(timeout=1.0)
            except TimeoutError:
                if audio and time.time() - last_audio >= 2.0:
                    break
                if time.time() - start > 20 and not audio:
                    break
                continue
            f = _vg_parse(data)
            ev = f.get(4, [b""])[0].decode("utf-8", "replace")
            if ev == "TTSResponse" and f.get(8):
                audio.extend(f[8][0]); last_audio = time.time()
            if ev in ("TTSEnded", "SessionFinished", "SessionClosed"):
                terminal = True
                break
            if ev in ("TTSException", "SessionFailed", "TTSError", "SessionCanceled"):
                msg = f.get(6, [b""])[0].decode("utf-8", "replace")
                raise RuntimeError(f"voicegenie {ev}: {msg}")
        if not audio:
            raise RuntimeError("voicegenie returned no audio")
        return bytes(audio)
    finally:
        if ws is not None:
            try:
                if sid:
                    ws.send(_vg_envelope("CancelSession", "{}", sid))
            except Exception:
                pass
            try:
                ws.close()
            except Exception:
                pass


# ---------------------------------------------------------------------------
# streaming chat
# ---------------------------------------------------------------------------
def sse(obj: dict) -> bytes:
    return ("data: " + json.dumps(obj, ensure_ascii=False, separators=(",", ":")) + "\n\n").encode("utf-8")


def stream_chat(text: str, cid: str | None, skill: str, deep_think: bool, ratio: str):
    """Yield JSON event dicts for a chat or image-skill request."""
    session = get_session()
    fp = (session.get("params") or {}).get("fp", "")
    is_image = (skill == "image") or (skill in ("auto", "") and is_image_prompt(text))
    if is_image:
        body = build_image_body(text, ratio or "1:1", fp)
        if cid:
            # Continue the current conversation instead of opening a new chat.
            body["completion_option"]["need_create_conversation"] = False
            body["conversation_id"] = cid
    else:
        # build_messages_body expects None/""/"0" for a new conversation
        if cid in ("", "0"):
            cid = None
        body = dd.build_messages_body(text, cid, bool(deep_think), fp)

    if cid:
        yield {"type": "meta", "conversation_id": cid}

    try:
        url, body_json, headers = dd.build_signed_request(session, body, "pure")
        headers = dict(headers)
        headers["Accept-Encoding"] = "identity"
        r = requests.post(url, data=body_json.encode("utf-8"), headers=headers, stream=True, timeout=(15, 180))
    except Exception as e:
        yield {"type": "error", "message": f"请求豆包失败: {type(e).__name__}: {e}"}
        return

    with r:
        if r.status_code != 200:
            try:
                detail = r.text[:500]
            except Exception:
                detail = ""
            yield {"type": "error", "message": f"豆包 HTTP {r.status_code}: {detail}"}
            return

        full_text, full_thinking = "", ""
        images: list[str] = []
        buf = b""
        done = False
        try:
            for chunk in r.iter_content(chunk_size=512):
                if not chunk:
                    continue
                buf += chunk
                while b"\n" in buf:
                    line, buf = buf.split(b"\n", 1)
                    line = line.strip()
                    if not line:
                        continue
                    if not line.startswith(b"data:"):
                        # Non-SSE JSON error (expired cookie / risk control)
                        try:
                            obj = json.loads(line.decode("utf-8", "replace"))
                            if isinstance(obj, dict) and any(k in obj for k in ("code", "error_code", "msg", "message")):
                                yield {"type": "error", "message": str(obj.get("error_msg") or obj.get("msg") or obj.get("message") or obj)[:500]}
                                done = True
                                break
                        except Exception:
                            pass
                        continue
                    raw = line[5:].strip().decode("utf-8", "replace")
                    if not raw or raw == "[DONE]":
                        continue
                    parsed = dd.parse_doubao_event(raw)
                    et = parsed.get("event_type")
                    if et == 2005:
                        inner = parsed.get("data") or {}
                        detail = inner.get("error_detail") if isinstance(inner.get("error_detail"), dict) else {}
                        code = detail.get("code", inner.get("code", inner.get("error_code")))
                        msg = detail.get("message") or inner.get("message") or inner.get("msg") or "unknown stream error"
                        yield {"type": "error", "message": f"豆包流错误 code={code}: {msg}"}
                        done = True
                        break
                    tdelta, thdelta = dd.extract_text_from_event(parsed)
                    if tdelta:
                        full_text += tdelta
                        yield {"type": "delta", "text": tdelta}
                    if thdelta:
                        full_thinking += thdelta
                        yield {"type": "thinking", "text": thdelta}
                    if is_image:
                        for u in extract_image_urls_from_event(parsed):
                            if u not in images:
                                images.append(u)
                                yield {"type": "image", "url": u}
                    newcid = dd.extract_conversation_id(parsed)
                    if newcid and newcid != "0" and newcid != cid:
                        cid = newcid
                        yield {"type": "meta", "conversation_id": cid}
                    if et == 2003:
                        done = True
                        break
                if done:
                    break
        except Exception as e:
            yield {"type": "error", "message": f"读取豆包响应失败: {type(e).__name__}: {e}"}
            done = True

        # Save conversation history
        if cid:
            now = time.time()
            append_conversation(cid, make_title(text), [
                {"role": "user", "content": text, "time": now, "skill": skill},
                {"role": "assistant", "content": full_text, "thinking": full_thinking,
                 "images": images, "time": now, "skill": skill},
            ])

        yield {"type": "done", "conversation_id": cid or "", "text": full_text,
               "thinking": full_thinking, "images": images, "done": done}


# ---------------------------------------------------------------------------
# HTTP server
# ---------------------------------------------------------------------------
class Handler(BaseHTTPRequestHandler):
    server_version = "DoubaoWeb/1.0"

    def log_message(self, fmt, *args):
        if os.environ.get("DOUBAO_WEB_VERBOSE"):
            sys.stderr.write("[web] " + (fmt % args) + "\n")

    def _send_json(self, obj, status=200):
        data = json.dumps(obj, ensure_ascii=False).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(data)

    def _read_json(self):
        try:
            n = int(self.headers.get("Content-Length", "0"))
        except ValueError:
            n = 0
        raw = self.rfile.read(n) if n > 0 else b"{}"
        try:
            return json.loads(raw.decode("utf-8"))
        except Exception:
            return None

    def _serve_static(self):
        path = urllib.parse.urlsplit(self.path).path
        if path in ("/", "/index.html"):
            f = STATIC_DIR / "index.html"
        elif path.startswith("/static/"):
            rel = path[len("/static/"):]
            f = (STATIC_DIR / rel).resolve()
            if STATIC_DIR.resolve() not in f.parents:
                self.send_error(403); return
        else:
            self.send_error(404); return
        if not f.exists() or not f.is_file():
            self.send_error(404); return
        data = f.read_bytes()
        ctype = {".html": "text/html; charset=utf-8", ".js": "application/javascript; charset=utf-8",
                 ".css": "text/css; charset=utf-8", ".png": "image/png", ".svg": "image/svg+xml"}.get(f.suffix, "application/octet-stream")
        self.send_response(200)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        path = urllib.parse.urlsplit(self.path).path
        if path == "/api/status":
            try:
                session = get_session()
                ok = bool(session.get("cookie") and session.get("params"))
                self._send_json({"ok": ok, "session": str(SESSION_PATH or ""), "user_agent": session.get("user_agent", "")[:80]})
            except Exception as e:
                self._send_json({"ok": False, "error": str(e)}, 200)
            return
        if path == "/api/conversations":
            with STORE_LOCK:
                migrate_legacy_store()
                index = load_index()
            rows = [{"id": c["id"], "title": c.get("title", "新对话"), "updated": c.get("updated", 0),
                     "preview": c.get("preview", ""), "count": int(c.get("count", 0))}
                    for c in index["conversations"]]
            rows.sort(key=lambda x: x["updated"], reverse=True)
            self._send_json({"conversations": rows})
            return
        if path.startswith("/api/messages/"):
            cid = urllib.parse.unquote(path[len("/api/messages/"):]).strip("/")
            qs = urllib.parse.parse_qs(urllib.parse.urlsplit(self.path).query)
            try:
                limit = int((qs.get("limit") or ["30"])[0])
            except ValueError:
                limit = 30
            before_raw = (qs.get("before") or [None])[0]
            try:
                before = int(before_raw) if before_raw is not None else None
            except ValueError:
                before = None
            page = read_message_page(cid, limit, before)
            if not page:
                self._send_json({"error": "not found"}, 404); return
            self._send_json(page); return
        if path == "/favicon.ico":
            self.send_response(204); self.end_headers(); return
        self._serve_static()

    def do_DELETE(self):
        path = urllib.parse.urlsplit(self.path).path
        if path.startswith("/api/conversations/"):
            cid = urllib.parse.unquote(path[len("/api/conversations/"):]).strip("/")
            with STORE_LOCK:
                migrate_legacy_store()
                index = load_index()
                index["conversations"] = [c for c in index["conversations"] if c.get("id") != cid]
                save_index(index)
                try:
                    _conv_path(cid).unlink(missing_ok=True)
                except Exception:
                    pass
            remote_ok = delete_remote_conversation(cid)
            self._send_json({"ok": True, "remote_deleted": remote_ok})
            return
        self.send_error(404)

    def do_POST(self):
        path = urllib.parse.urlsplit(self.path).path
        if path == "/api/chat":
            obj = self._read_json()
            if not isinstance(obj, dict):
                self._send_json({"error": "invalid json"}, 400); return
            text = str(obj.get("message", "")).strip()
            if not text:
                self._send_json({"error": "empty message"}, 400); return
            cid = obj.get("conversation_id") or None
            skill = str(obj.get("skill") or "auto")
            if skill not in ("image", "chat", "auto"):
                skill = "auto"
            deep = bool(obj.get("deep_think"))
            ratio = str(obj.get("ratio") or "1:1")
            max_len = 8000
            if len(text) > max_len:
                self._send_json({"error": "message too long"}, 400); return

            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream; charset=utf-8")
            self.send_header("Cache-Control", "no-cache")
            self.send_header("X-Accel-Buffering", "no")
            self.end_headers()
            try:
                for ev in stream_chat(text, cid, skill, deep, ratio):
                    self.wfile.write(sse(ev)); self.wfile.flush()
            except (BrokenPipeError, ConnectionResetError):
                return
            except Exception as e:
                try:
                    self.wfile.write(sse({"type": "error", "message": f"server error: {type(e).__name__}: {e}"})); self.wfile.flush()
                except Exception:
                    pass
            return
        if path == "/api/tts":
            obj = self._read_json()
            if not isinstance(obj, dict):
                self._send_json({"error": "invalid json"}, 400); return
            cid = str(obj.get("conversation_id") or "").strip()
            if not cid:
                self._send_json({"error": "conversation_id required"}, 400); return
            try:
                audio = doubao_tts(cid, str(obj.get("text") or ""))
            except Exception as e:
                self._send_json({"error": f"豆包朗读失败: {type(e).__name__}: {e}"}, 502); return
            if not audio:
                self._send_json({"error": "豆包朗读没有返回音频"}, 502); return
            self.send_response(200)
            self.send_header("Content-Type", "audio/ogg")
            self.send_header("Content-Length", str(len(audio)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            try:
                self.wfile.write(audio)
            except (BrokenPipeError, ConnectionResetError):
                pass
            return
        self.send_error(404)


def main():
    ap = argparse.ArgumentParser(description="Self-hosted Doubao web chat")
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=8765)
    ap.add_argument("--session", default=None)
    ap.add_argument("--no-browser", action="store_true")
    args = ap.parse_args()
    try:
        load_session(args.session)
        migrate_legacy_store()
    except Exception as e:
        print(f"[fatal] cannot load Doubao session: {e}", file=sys.stderr)
        print("Set DOUBAO_SESSION or --session to a har_session.json exported by doubao_cli export-session.", file=sys.stderr)
        return 2
    server = ThreadingHTTPServer((args.host, args.port), Handler)
    server.daemon_threads = True
    url = f"http://{args.host if args.host != '0.0.0.0' else '127.0.0.1'}:{args.port}/"
    print(f"Doubao Web listening on {url}")
    print(f"Session: {SESSION_PATH}")
    print("Press Ctrl+C to stop.")
    if not args.no_browser:
        try:
            threading.Timer(0.6, lambda: webbrowser.open(url)).start()
        except Exception:
            pass
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\nbye")
    finally:
        server.server_close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

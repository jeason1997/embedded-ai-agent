#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""doubao-cli — 用已登录的豆包网页会话在终端里对话（非官方工具）。

工作原理（基于 2026-12 的网页 bundle 静态分析与实际探测）：
  1. 用 Playwright 启动本机 Edge/Chrome 的持久化用户目录打开 https://www.doubao.com/chat/ ；
  2. 页面里的 webmssdk 会 hook window.fetch，自动给同源请求追加 a_bogus / msToken 签名；
  3. 在页面上下文里 fetch('/chat/completion?...')，直接读回 SSE 流并解析回答；
  4. conversation_id 从 SSE_ACK 事件里取得并保存在 ~/.doubao-cli/sessions.json ，
     之后的轮次只带 conversation_id，由豆包服务端维护上下文（与网页版一致）。

依赖：pip install playwright   （Windows 直接用系统自带 Edge，无需 playwright install）
"""
from __future__ import annotations

import argparse
import asyncio
import hmac
import json
import os
import re
import secrets
import sys
import time
import uuid
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Optional
from urllib.parse import urlsplit

VERSION = "0.1.0"
CHAT_URL = "https://www.doubao.com/chat/"
ORIGIN = "https://www.doubao.com"
DEFAULT_BOT_ID = "7338286299411103781"   # 网页版默认“豆包”bot，取自当前页面 SSR 数据
AID = "497858"
PC_VERSION = "3.50.7"
VERSION_CODE = "20800"
try:
    from direct.doubao_signer import USER_AGENT as DIRECT_USER_AGENT
except Exception:  # pragma: no cover - keep export usable if direct/ is missing
    DIRECT_USER_AGENT = (
        "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
        "(KHTML, like Gecko) Chrome/135.0.0.0 Safari/537.36"
    )


class CliError(RuntimeError):
    pass


# ---------------------------------------------------------------------------
# 本地配置与会话存储
# ---------------------------------------------------------------------------

def app_home() -> Path:
    return Path(os.environ.get("DOUBAO_CLI_HOME") or (Path.home() / ".doubao-cli")).expanduser()


def profile_dir() -> Path:
    # For power users / testing against an already logged-in Edge/Chrome profile:
    # point directly at its User Data directory while the browser is closed.
    override = os.environ.get("DOUBAO_CLI_USER_DATA_DIR")
    if override:
        return Path(override).expanduser()
    return app_home() / "browser-profile"


def sessions_path() -> Path:
    return app_home() / "sessions.json"


def load_sessions() -> dict:
    p = sessions_path()
    if p.exists():
        try:
            data = json.loads(p.read_text(encoding="utf-8"))
            if isinstance(data, dict) and isinstance(data.get("sessions"), dict):
                data.setdefault("version", 1)
                data.setdefault("current", "default")
                return data
        except Exception:
            pass
    return {"version": 1, "current": "default", "sessions": {}}


def save_sessions(data: dict) -> None:
    p = sessions_path()
    p.parent.mkdir(parents=True, exist_ok=True)
    tmp = p.with_suffix(".json.tmp")
    tmp.write_text(json.dumps(data, ensure_ascii=False, indent=1), encoding="utf-8")
    os.replace(tmp, p)
    try:
        os.chmod(p, 0o600)
    except Exception:
        pass


def ensure_session(data: dict, name: str) -> dict:
    ent = data["sessions"].get(name)
    if not isinstance(ent, dict):
        ent = {}
        data["sessions"][name] = ent
    return ent


def print_sessions(data: dict) -> None:
    sessions = data.get("sessions") or {}
    if not sessions:
        print("（还没有本地会话记录）")
        return
    cur = data.get("current")
    print(f"{'*' if cur else ' '} {'会话名':<14} {'会话 ID':<24} {'更新时间':<18} 标题")
    for name, ent in sorted(sessions.items()):
        cid = str(ent.get("conversation_id") or "-")
        ts = ent.get("updated_at")
        when = time.strftime("%Y-%m-%d %H:%M", time.localtime(ts)) if isinstance(ts, (int, float)) else "-"
        title = str(ent.get("title") or "")
        mark = "*" if name == cur else " "
        print(f"{mark} {name:<14} {cid:<24} {when:<18} {title}")


# ---------------------------------------------------------------------------
# SSE 解析：把豆包 /chat/completion 的事件流还原成文本 / 思考 / 代码
# ---------------------------------------------------------------------------

@dataclass
class StreamState:
    answer_parts: list[str] = field(default_factory=list)
    think_parts: list[str] = field(default_factory=list)
    code_parts: list[str] = field(default_factory=list)
    code_lang: str = ""
    conversation_id: Optional[str] = None
    last_block_type: Optional[int] = None
    error: Optional[tuple] = None
    end_type: Any = None
    saw_reply_end: bool = False
    fallback_answer: Optional[str] = None
    fallback_think: Optional[str] = None
    fallback_code: Optional[str] = None
    fallback_code_lang: str = ""
    raw_event_count: int = 0


def _maybe_json(v: Any) -> Any:
    if isinstance(v, str):
        s = v.strip()
        if s[:1] in "{[":
            try:
                return json.loads(s)
            except Exception:
                return v
    return v


def _to_int(v: Any) -> Optional[int]:
    try:
        if v is None or isinstance(v, bool):
            return None
        return int(v)
    except Exception:
        return None


def _extract_content_delta(content: Any, block_type: Any = None) -> tuple[str, str, str, str]:
    """从一个 content_block 的 content 对象里取出 (answer, think, code, language)。"""
    content = _maybe_json(content)
    bt = _to_int(block_type)
    ans = think = code = lang = ""
    if isinstance(content, str):
        return ("", content, "", "") if bt == 10040 else (content, "", "", "")
    if not isinstance(content, dict):
        return "", "", "", ""

    tb = _maybe_json(content.get("text_block"))
    if isinstance(tb, dict):
        t = tb.get("text")
        if isinstance(t, str):
            ans = t
    elif isinstance(tb, str):
        ans = tb

    th = _maybe_json(content.get("thinking_block"))
    if isinstance(th, dict):
        for key in ("text", "content", "think", "thinking"):
            v = th.get(key)
            if isinstance(v, str) and v:
                think = v
                break
        if not think:
            v = th.get("title")
            if isinstance(v, str):
                think = v
    elif isinstance(th, str):
        think = th

    cb = _maybe_json(content.get("code_block"))
    if isinstance(cb, dict):
        c = cb.get("code")
        if isinstance(c, str):
            code = c
        l = cb.get("language") or cb.get("lang") or ""
        if isinstance(l, str):
            lang = l
    elif isinstance(cb, str):
        code = cb

    if not ans and not think and not code:
        # writeChunkDelta 用 content 对象的第一个 key 作为增量字段名；
        # 某些事件直接给 {"text": "..."}，这里作为兜底。
        t = content.get("text")
        if isinstance(t, str) and t:
            if bt == 10040 or "thinking_block" in content:
                think = t
            else:
                ans = t
    return ans, think, code, lang


def _blocks_from(data: dict) -> list:
    """从 FULL_MSG_NOTIFY / STREAM_MSG_NOTIFY 等事件里找到 content_block 列表。"""
    def blocks_of(obj: Any) -> Optional[list]:
        obj = _maybe_json(obj)
        if isinstance(obj, dict):
            b = obj.get("content_block")
            if isinstance(b, list):
                return b
        return None

    content = _maybe_json(data.get("content"))
    if isinstance(content, dict):
        b = blocks_of(content)
        if b is not None:
            return b
    b = blocks_of(data)
    if b is not None:
        return b
    msg = _maybe_json(data.get("message"))
    if isinstance(msg, dict):
        b = blocks_of(msg)
        if b is not None:
            return b
        c = _maybe_json(msg.get("content"))
        if isinstance(c, dict):
            b = blocks_of(c)
            if b is not None:
                return b
    return []


def process_sse_event(state: StreamState, event_name: str, data: Any) -> tuple[str, str, str]:
    """处理一个 SSE 事件，返回本次新增的 (answer_delta, think_delta, code_delta)。"""
    ev = (event_name or "").strip().upper()
    data = _maybe_json(data)
    if not isinstance(data, dict):
        return "", "", ""
    state.raw_event_count += 1

    # 错误事件
    if ev == "STREAM_ERROR" or ("error_code" in data and ("error_msg" in data or "error_message" in data)):
        state.error = (
            data.get("error_code", data.get("code")),
            str(data.get("error_msg") or data.get("error_message") or data.get("message") or ""),
            data.get("extra"),
        )
        return "", "", ""
    if ev == "NON_SSE_RESPONSE":
        # 少数错误（如登录失效）会以普通 JSON 而不是 SSE 返回。
        code = data.get("error_code", data.get("code"))
        msg = data.get("error_msg") or data.get("msg") or data.get("message") or ""
        if code is not None or msg:
            state.error = (code if code is not None else "non_sse", str(msg), data.get("extra"))
        return "", "", ""

    # 会话 ID
    ack = _maybe_json(data.get("ack_client_meta"))
    if isinstance(ack, dict):
        cid = ack.get("conversation_id")
        if cid not in (None, "", "0", 0):
            state.conversation_id = str(cid)
    meta = _maybe_json(data.get("meta"))
    if isinstance(meta, dict) and not state.conversation_id:
        cid = meta.get("conversation_id")
        if cid not in (None, "", "0", 0):
            state.conversation_id = str(cid)

    if ev == "SSE_REPLY_END":
        state.saw_reply_end = True
        state.end_type = data.get("end_type")

    ans_chunks: list[str] = []
    think_chunks: list[str] = []
    code_chunks: list[str] = []

    # 新版流式协议：STREAM_CHUNK 先给 patch 模板，CHUNK_DELTA 再给纯文本增量。
    if ev == "CHUNK_DELTA":
        t = data.get("text")
        if isinstance(t, str) and t:
            if state.last_block_type == 10040:
                think_chunks.append(t)
            else:
                ans_chunks.append(t)
        for key in ("thinking", "think"):
            v = data.get(key)
            if isinstance(v, str) and v:
                think_chunks.append(v)
                break

    # 补丁形式（STREAM_CHUNK 等）
    ops = data.get("patch_op")
    if isinstance(ops, list):
        for op in ops:
            if not isinstance(op, dict):
                continue
            pv = _maybe_json(op.get("patch_value"))
            if not isinstance(pv, dict):
                continue
            blocks = pv.get("content_block")
            if isinstance(blocks, list):
                for b in blocks:
                    if not isinstance(b, dict):
                        continue
                    bt = _to_int(b.get("block_type"))
                    if bt is not None:
                        state.last_block_type = bt
                    a, th, c, lang = _extract_content_delta(b.get("content"), bt)
                    if a:
                        ans_chunks.append(a)
                    if th:
                        think_chunks.append(th)
                    if c:
                        code_chunks.append(c)
                        if lang:
                            state.code_lang = lang
            if op.get("patch_object") == 102:
                parsed = _maybe_json(pv.get("content"))
                if isinstance(parsed, dict):
                    t = parsed.get("text")
                    if isinstance(t, str) and t:
                        if state.last_block_type == 10040:
                            think_chunks.append(t)
                        else:
                            ans_chunks.append(t)
    elif ev in ("STREAM_MSG_NOTIFY", "MESSAGE", ""):
        for b in _blocks_from(data):
            if not isinstance(b, dict):
                continue
            bt = _to_int(b.get("block_type"))
            a, th, c, lang = _extract_content_delta(b.get("content"), bt)
            if a:
                ans_chunks.append(a)
            if th:
                think_chunks.append(th)
            if c:
                code_chunks.append(c)
                if lang:
                    state.code_lang = lang

    # 完整消息只作为兜底快照，不直接追加，避免和增量重复。
    if ev in ("FULL_MSG_NOTIFY", "ASYNC_CHUNK_SNAPSHOT"):
        fa: list[str] = []
        ft: list[str] = []
        fc: list[str] = []
        flang = ""
        for b in _blocks_from(data):
            if not isinstance(b, dict):
                continue
            a, th, c, lang = _extract_content_delta(b.get("content"), b.get("block_type"))
            if a:
                fa.append(a)
            if th:
                ft.append(th)
            if c:
                fc.append(c)
                if lang:
                    flang = lang
        if fa:
            state.fallback_answer = "".join(fa)
        if ft:
            state.fallback_think = "".join(ft)
        if fc:
            state.fallback_code = "".join(fc)
            if flang:
                state.fallback_code_lang = flang

    a = "".join(ans_chunks)
    th = "".join(think_chunks)
    c = "".join(code_chunks)
    if a:
        state.answer_parts.append(a)
    if th:
        state.think_parts.append(th)
    if c:
        state.code_parts.append(c)
    return a, th, c


def render_final(state: StreamState) -> str:
    ans = "".join(state.answer_parts)
    if not ans and state.fallback_answer:
        ans = state.fallback_answer
    code = "".join(state.code_parts)
    lang = state.code_lang
    if not code and state.fallback_code:
        code = state.fallback_code
        lang = state.fallback_code_lang or lang
    if code:
        fence = "```" + (lang or "") + "\n" + code
        if not fence.endswith("\n"):
            fence += "\n"
        fence += "```"
        ans = (ans + "\n\n" + fence) if ans else fence
    return ans


def describe_error(code: Any, msg: str, extra: Any) -> str:
    s = f"豆包返回错误 code={code} msg={msg}"
    c = str(code)
    if c == "710022004":
        s += (
            "\n服务端要求人机验证（extra.decision 里 type=verify）。常见于未登录、自动化环境或请求过快。"
            "\n建议：1) 运行 `doubao-cli login` 在可见浏览器里完成登录；"
            "\n      2) 用 `doubao-cli chat --headed` 打开可见浏览器，先在页面里手动发一条消息/完成验证，再回终端重试；"
            "\n      3) 等待几分钟或更换网络后重试。"
        )
    elif c == "710022002":
        s += "\n触发频率限制，请等待一段时间再试，避免连续快速请求。"
    elif c == "710012000":
        s += "\n登录态可能已失效，请重新运行 `doubao-cli login`。"
    if extra is not None:
        try:
            ex = extra if isinstance(extra, str) else json.dumps(extra, ensure_ascii=False)
        except Exception:
            ex = str(extra)
        s += "\nextra: " + ex[:300]
    return s


# ---------------------------------------------------------------------------
# 请求体（根据网页 bundle 与实测校准；保持与网页版一致的字段名）
# ---------------------------------------------------------------------------

def build_payload(text: str, conversation_id: Optional[str], bot_id: str, deep_think: bool, fp: str) -> dict:
    need_create = not conversation_id
    now_ms = int(time.time() * 1000)
    now_sec = int(time.time())
    msg_uuid = str(uuid.uuid4())
    local_conv_id = f"local_{uuid.uuid4().int % 10**16}" if need_create else ""
    flag = 1 if deep_think else 0
    return {
        "client_meta": {
            "local_conversation_id": local_conv_id,
            "conversation_id": conversation_id or "",
            "bot_id": bot_id,
            "last_section_id": "",
            "last_message_index": None,
            "local_permissions": [],
        },
        "messages": [{
            "local_message_id": msg_uuid,
            "content_block": [{
                "block_type": 10000,
                "content": {
                    "text_block": {"text": text, "icon_url": "", "icon_url_dark": "", "summary": ""},
                    "pc_event_block": "",
                },
                "block_id": str(uuid.uuid4()),
                "parent_id": "",
                "meta_info": [],
                "append_fields": [],
            }],
            "message_status": 0,
        }],
        "option": {
            "send_message_scene": "",
            "create_time_ms": now_ms,
            "collect_id": "",
            "is_audio": False,
            "answer_with_suggest": False,
            "tts_switch": False,
            "need_deep_think": flag,
            "click_clear_context": False,
            "from_suggest": False,
            "is_regen": False,
            "is_replace": False,
            "disable_sse_cache": False,
            "select_text_action": "",
            "resend_for_regen": False,
            "scene_type": 0,
            "unique_key": str(uuid.uuid4()),
            "start_seq": 0,
            "need_create_conversation": need_create,
            "regen_query_id": [],
            "edit_query_id": [],
            "regen_instruction": "",
            "no_replace_for_regen": False,
            "message_from": 0,
            "shared_app_name": "",
            "shared_app_id": "",
            "sse_recv_event_options": {"support_chunk_delta": True},
            "is_ai_playground": False,
            "recovery_option": {
                "is_recovery": False,
                "req_create_time_sec": now_sec,
                "append_sse_event_scene": 0,
            },
            "message_storage_type": 0,
        },
        "ext": {
            "use_deep_think": str(flag),
            "fp": fp or "",
            "collection_id": "",
            "commerce_credit_config_enable": "0",
            "sub_conv_firstmet_type": "1" if need_create else "0",
        },
    }


def build_query_params(p: dict) -> dict:
    return {
        "aid": AID,
        "device_id": p.get("device_id", ""),
        "device_platform": "web",
        "fp": p.get("fp", ""),
        "language": "zh",
        "pc_version": PC_VERSION,
        "pkg_type": "release_version",
        "real_aid": AID,
        "region": "",
        "samantha_web": "1",
        "sys_region": "",
        "tea_uuid": p.get("web_id", ""),
        "use-olympus-account": "1",
        "version_code": VERSION_CODE,
        "web_id": p.get("web_id", ""),
        "web_tab_id": str(uuid.uuid4()),
        "doubao_device_platform": "web",
        "os": "windows" if os.name == "nt" else "linux",
        "doubao_pc_version": PC_VERSION,
        "web_platform": "browser",
    }


EXTRACT_PARAMS_JS = r"""
() => {
  const out = {device_id: '', web_id: '', fp: '', csrf: ''};
  try { const sw = JSON.parse(localStorage.getItem('samantha_web_web_id') || '{}'); out.device_id = sw.web_id || ''; } catch (e) {}
  try { const tea = JSON.parse(localStorage.getItem('__tea_cache_tokens_497858') || '{}'); out.web_id = tea.web_id || ''; } catch (e) {}
  try {
    for (const part of document.cookie.split(';')) {
      const c = part.trim();
      if (c.startsWith('s_v_web_id=')) out.fp = c.slice('s_v_web_id='.length);
      else if (c.startsWith('passport_csrf_token=')) out.csrf = c.slice('passport_csrf_token='.length);
    }
  } catch (e) {}
  return out;
}
"""

# 在页面上下文里发起请求。页面自带的 webmssdk 会处理 /chat/completion 的签名。
START_FETCH_JS = r"""
(args) => {
  const st = window.__doubaoCli = {events: [], done: false, error: null, status: 0, contentType: ''};
  (async () => {
    try {
      const params = new URLSearchParams(args.params);
      const url = '/chat/completion?' + params.toString();
      const headers = {'Content-Type': 'application/json', 'agw-js-conv': 'str'};
      if (args.csrf) headers['x-tt-passport-csrf-token'] = args.csrf;
      const res = await fetch(url, {method: 'POST', headers: headers, body: args.payload, credentials: 'include'});
      st.status = res.status;
      st.contentType = res.headers.get('content-type') || '';
      if (!res.ok) {
        let t = '';
        try { t = await res.text(); } catch (e) {}
        st.error = 'HTTP ' + res.status + ': ' + String(t).slice(0, 800);
        st.done = true;
        return;
      }
      if (st.contentType && !st.contentType.toLowerCase().includes('text/event-stream')) {
        // 少数错误（例如登录态失效）返回普通 JSON。
        let t = '';
        try { t = await res.text(); } catch (e) {}
        try {
          st.events.push({event: 'NON_SSE_RESPONSE', data: JSON.parse(t)});
        } catch (e) {
          st.events.push({event: 'NON_SSE_RESPONSE', data: {message: String(t).slice(0, 800)}});
        }
        st.done = true;
        return;
      }
      if (!res.body) { st.error = 'response has no readable body'; st.done = true; return; }
      const reader = res.body.getReader();
      const decoder = new TextDecoder('utf-8');
      let buf = '', evName = '', dataLines = [], eventId = '';
      const flush = () => {
        if (dataLines.length) {
          const ds = dataLines.join('\n');
          if (ds && ds !== '{}' && ds !== '[DONE]') {
            try {
              st.events.push({event: evName || 'message', id: eventId, data: JSON.parse(ds)});
            } catch (e) {
              st.events.push({event: evName || 'message', id: eventId, parse_error: String(e), raw: ds.slice(0, 500)});
            }
          }
        }
        evName = ''; dataLines = []; eventId = '';
      };
      while (true) {
        const chunk = await reader.read();
        if (chunk.value && chunk.value.length) buf += decoder.decode(chunk.value, {stream: !chunk.done});
        if (chunk.done) buf += decoder.decode();
        let idx;
        while ((idx = buf.indexOf('\n')) >= 0) {
          let line = buf.slice(0, idx);
          buf = buf.slice(idx + 1);
          if (line.endsWith('\r')) line = line.slice(0, -1);
          if (line === '') { flush(); continue; }
          if (line.startsWith(':')) continue;
          if (line.startsWith('event:')) { evName = line.slice(6).trim(); continue; }
          if (line.startsWith('data:')) { let d = line.slice(5); if (d.startsWith(' ')) d = d.slice(1); dataLines.push(d); continue; }
          if (line.startsWith('id:')) { eventId = line.slice(3).trim(); continue; }
        }
        if (chunk.done) break;
      }
      if (buf.trim()) {
        let line = buf.trim();
        if (line.startsWith('data:')) { let d = line.slice(5); if (d.startsWith(' ')) d = d.slice(1); dataLines.push(d); }
      }
      flush();
      st.done = true;
    } catch (e) {
      st.error = String(e && e.stack ? e.stack : e);
      st.done = true;
    }
  })();
  return true;
}
"""

POLL_JS = r"""
() => {
  const s = window.__doubaoCli;
  if (!s) return {missing: true};
  const events = s.events.splice(0, s.events.length);
  return {events: events, done: s.done, error: s.error, status: s.status, contentType: s.contentType};
}
"""

FETCH_HOOKED_JS = r"""
() => {
  try {
    return typeof window.fetch === 'function' && !window.fetch.toString().includes('native code');
  } catch (e) { return false; }
}
"""


@dataclass
class SendResult:
    answer: str
    conversation_id: Optional[str]
    thinking: str = ""
    raw_event_count: int = 0


class ChatUI:
    def __init__(self, page: Any, bot_id: str = DEFAULT_BOT_ID, timeout: float = 300.0,
                 show_think: bool = False, raw: bool = False, dump_events: Optional[str] = None,
                 emit: bool = True):
        self.page = page
        self.bot_id = bot_id
        self.timeout = timeout
        self.show_think = show_think
        self.raw = raw
        self.dump_events = dump_events
        self.emit = emit

    async def send(self, text: str, conversation_id: Optional[str] = None, deep_think: bool = False) -> SendResult:
        params = await self.page.evaluate(EXTRACT_PARAMS_JS)
        payload = build_payload(text, conversation_id, self.bot_id, deep_think, params.get("fp", ""))
        query = build_query_params(params)

        state = StreamState()
        dump_f = None
        if self.dump_events:
            dp = Path(self.dump_events).expanduser()
            dp.parent.mkdir(parents=True, exist_ok=True)
            dump_f = open(dp, "a", encoding="utf-8")

        started = time.monotonic()
        think_started = False
        answer_printed = False
        try:
            await self.page.evaluate(START_FETCH_JS, {
                "params": query,
                "payload": json.dumps(payload, ensure_ascii=False),
                "csrf": params.get("csrf", ""),
            })

            while True:
                snap = await self.page.evaluate(POLL_JS)
                if not isinstance(snap, dict) or snap.get("missing"):
                    raise CliError("页面内的请求状态丢失（页面可能被刷新/跳转），请重试。")
                for item in snap.get("events") or []:
                    ev = str(item.get("event") or "message")
                    if dump_f is not None:
                        dump_f.write(json.dumps(item, ensure_ascii=False) + "\n")
                        dump_f.flush()
                    if self.raw:
                        preview = json.dumps(item, ensure_ascii=False)
                        sys.stderr.write("[raw] " + preview[:700] + ("\n" if len(preview) <= 700 else " …\n"))
                        sys.stderr.flush()
                    if "parse_error" in item:
                        continue
                    delta, think_delta, _code_delta = process_sse_event(state, ev, item.get("data"))
                    if think_delta and self.show_think and self.emit:
                        if not think_started:
                            sys.stderr.write("[思考] ")
                            think_started = True
                        sys.stderr.write(think_delta)
                        sys.stderr.flush()
                    if delta:
                        if self.emit:
                            sys.stdout.write(delta)
                            sys.stdout.flush()
                            answer_printed = True
                    if state.error:
                        break
                if state.error:
                    break
                if snap.get("error"):
                    raise CliError("浏览器内 fetch 失败: " + str(snap.get("error"))[:800])
                if snap.get("done"):
                    break
                if time.monotonic() - started > self.timeout:
                    raise CliError(f"等待豆包响应超时（{self.timeout:.0f}s）。可增大 --timeout 或加 --raw 查看事件。")
                await asyncio.sleep(0.06)
        finally:
            if dump_f is not None:
                dump_f.close()
            if think_started:
                sys.stderr.write("\n")
                sys.stderr.flush()

        if state.error:
            if answer_printed:
                sys.stdout.write("\n")
                sys.stdout.flush()
            code, msg, extra = state.error
            raise CliError(describe_error(code, msg, extra))

        full = render_final(state)
        streamed = "".join(state.answer_parts)
        if not full:
            raise CliError(
                "没有从 SSE 事件中提取到回答文本（共收到 "
                f"{state.raw_event_count} 个事件）。协议可能已变化，请加 --raw 或 --dump-events FILE 再试。"
            )
        if full.startswith(streamed):
            suffix = full[len(streamed):]
        else:
            suffix = ("\n" if answer_printed else "") + full
        if suffix and self.emit:
            sys.stdout.write(suffix)
            sys.stdout.flush()
        if self.emit:
            sys.stdout.write("\n")
            sys.stdout.flush()

        cid = state.conversation_id or conversation_id
        if cid is None and self.emit:
            sys.stderr.write("[warn] 没有解析到 conversation_id，下一轮将开启新会话（可加 --raw 查看事件）。\n")
            sys.stderr.flush()
        think_all = "".join(state.think_parts) or (state.fallback_think or "")
        return SendResult(answer=full, conversation_id=cid, thinking=think_all, raw_event_count=state.raw_event_count)


# ---------------------------------------------------------------------------
# 浏览器生命周期
# ---------------------------------------------------------------------------

def get_async_playwright():
    try:
        from playwright.async_api import async_playwright  # type: ignore
        return async_playwright
    except Exception as e:  # pragma: no cover
        raise CliError(
            "未安装 playwright。请先运行：\n"
            "  pip install playwright\n"
            "Windows 上会直接使用系统自带的 Edge，无需再下载浏览器；Linux/macOS 可再运行 playwright install chromium。\n"
            f"原始错误: {e}"
        )


async def launch_context(pw: Any, headless: bool) -> tuple[Any, str]:
    prof = profile_dir()
    prof.mkdir(parents=True, exist_ok=True)
    args = [
        "--no-sandbox",
        "--no-first-run",
        "--no-default-browser-check",
        "--disable-blink-features=AutomationControlled",
    ]
    env_choice = (os.environ.get("DOUBAO_CLI_BROWSER") or "").strip()
    candidates: list[Optional[str]] = []
    if env_choice:
        candidates.append(None if env_choice.lower() in ("chromium", "bundled", "playwright") else env_choice)
    for c in ("msedge", "chrome", None):
        if c not in candidates:
            candidates.append(c)

    errors: list[str] = []
    for channel in candidates:
        kwargs = dict(
            user_data_dir=str(prof), headless=headless, args=args,
            locale="zh-CN", viewport={"width": 1360, "height": 860},
        )
        if channel:
            kwargs["channel"] = channel
        try:
            ctx = await pw.chromium.launch_persistent_context(**kwargs)
            return ctx, (channel or "playwright-chromium")
        except Exception as e:
            first = (str(e).strip().splitlines() or [type(e).__name__])[0]
            errors.append(f"{channel or 'chromium'}: {first[:180]}")
    raise CliError(
        "无法启动浏览器。已尝试：" + " | ".join(errors) +
        "\n请确认已安装 Edge/Chrome，或执行 `playwright install chromium`；也可用环境变量 DOUBAO_CLI_BROWSER=msedge|chrome 指定。"
    )


def first_page(ctx: Any) -> Any:
    return ctx.pages[0] if ctx.pages else None


async def get_first_page(ctx: Any) -> Any:
    page = first_page(ctx)
    if page is None:
        page = await ctx.new_page()
    return page


async def open_chat_page(page: Any) -> None:
    await page.goto(CHAT_URL, wait_until="domcontentloaded", timeout=60000)
    await asyncio.sleep(1.0)


async def has_session_cookie(ctx: Any) -> bool:
    try:
        cookies = await ctx.cookies([ORIGIN])
    except Exception:
        return False
    for c in cookies:
        if c.get("name") in ("sessionid", "sessionid_ss") and len(str(c.get("value") or "")) > 8:
            return True
    return False


async def wait_for_fetch_hook(page: Any, timeout: float = 30.0) -> bool:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            if await page.evaluate(FETCH_HOOKED_JS):
                return True
        except Exception:
            pass
        await asyncio.sleep(1.0)
    return False


# ---------------------------------------------------------------------------
# 子命令
# ---------------------------------------------------------------------------

async def cmd_login(args: Any) -> int:
    async_playwright = get_async_playwright()
    async with async_playwright() as pw:
        ctx, label = await launch_context(pw, headless=False)
        try:
            page = await get_first_page(ctx)
            await open_chat_page(page)
            print(f"[login] 浏览器: {label}；配置目录: {profile_dir()}", file=sys.stderr)
            if await has_session_cookie(ctx):
                print("已检测到登录态，无需重复登录。")
                return 0
            print("已打开豆包网页。请在弹出的浏览器窗口里点击“登录”，用豆包 App 扫码或按页面提示完成登录。", file=sys.stderr)
            print(f"等待登录中（最长 {args.timeout} 秒）……", file=sys.stderr)
            deadline = time.monotonic() + args.timeout
            logged = False
            while time.monotonic() < deadline:
                if await has_session_cookie(ctx):
                    logged = True
                    break
                await asyncio.sleep(2.0)
            if not logged:
                print("等待登录超时。请重新运行 doubao-cli login。", file=sys.stderr)
                return 2
            await asyncio.sleep(2.0)
            print("登录成功，登录态已保存到本地浏览器配置目录。")
            return 0
        finally:
            try:
                await ctx.close()
            except Exception:
                pass


async def cmd_doctor(args: Any) -> int:
    async_playwright = get_async_playwright()
    async with async_playwright() as pw:
        ctx, label = await launch_context(pw, headless=not args.headed)
        try:
            page = await get_first_page(ctx)
            await open_chat_page(page)
            logged = await has_session_cookie(ctx)
            hooked = await wait_for_fetch_hook(page, 30.0)
            try:
                title = await page.title()
            except Exception:
                title = ""
            print(f"Playwright : OK (browser={label})")
            print(f"Profile dir: {profile_dir()}")
            print(f"Page title : {title}")
            print(f"Login      : {'已登录' if logged else '未登录（请运行 doubao-cli login）'}")
            print(f"Fetch hook : {'active (a_bogus/msToken 由页面自动签名)' if hooked else 'NOT detected'}")
            print(f"Sessions   : {sessions_path()}")
            if not logged:
                print("提示：未登录时调用 /chat/completion 通常会被风控拦截（710022004）。")
            return 0
        finally:
            try:
                await ctx.close()
            except Exception:
                pass


async def cmd_export_session(args: Any) -> int:
    """把已登录浏览器的 Cookie/设备参数导出成直连会话文件（供 direct/ 下的无浏览器客户端使用）。"""
    async_playwright = get_async_playwright()
    async with async_playwright() as pw:
        ctx, label = await launch_context(pw, headless=not args.headed)
        try:
            page = await get_first_page(ctx)
            await open_chat_page(page)
            if not await has_session_cookie(ctx):
                print("错误：未检测到豆包登录态。请先运行 `doubao-cli login`，确认登录成功后再导出。", file=sys.stderr)
                return 3
            params: dict = {}
            for _ in range(15):
                params = await page.evaluate(EXTRACT_PARAMS_JS)
                if params.get("device_id") and params.get("web_id"):
                    break
                await asyncio.sleep(1.0)
            cookies = await ctx.cookies()
            jar: dict[str, str] = {}
            for c in cookies:
                dom = (c.get("domain") or "").lower()
                name = c.get("name") or ""
                value = c.get("value")
                if "doubao.com" in dom and name and isinstance(value, str):
                    jar[name] = value
            if "sessionid" not in jar and "sessionid_ss" not in jar:
                print("错误：Cookie 中未找到 sessionid，无法导出有效登录态。", file=sys.stderr)
                return 3
            ms_token = jar.get("msToken", "")
            session = {
                "version": 1,
                "exported_at": int(time.time()),
                "user_agent": DIRECT_USER_AGENT,
                "cookie": "; ".join(f"{k}={v}" for k, v in jar.items()),
                "params": {
                    "device_id": params.get("device_id", ""),
                    "web_id": params.get("web_id", ""),
                    "tea_uuid": params.get("web_id", ""),
                    "web_tab_id": str(uuid.uuid4()),
                    "fp": params.get("fp", ""),
                    "msToken": ms_token,
                },
                "cookies": jar,
            }
            out = Path(args.output).expanduser()
            out.parent.mkdir(parents=True, exist_ok=True)
            out.write_text(json.dumps(session, ensure_ascii=False, indent=1), encoding="utf-8")
            try:
                os.chmod(out, 0o600)
            except Exception:
                pass
            print(f"已导出直连会话到：{out.resolve()}")
            print(f"  域名匹配 doubao.com 的 Cookie: {len(jar)} 个；"
                  f"device_id={'有' if session['params']['device_id'] else '空'}；"
                  f"web_id={'有' if session['params']['web_id'] else '空'}；"
                  f"fp={'有' if session['params']['fp'] else '空'}；"
                  f"msToken={'有' if ms_token else '空(直连时会随机生成)'}")
            print("警告：该文件内含 sessionid 等登录 Cookie，等同于账号凭据；只拷给你自己的设备，不要提交到仓库或发给他人。")
            print("下一步：python direct\\doubao_direct.py " + str(out) + " \"你好\"   # 先在 PC 上验证无浏览器直连")
            return 0
        finally:
            try:
                await ctx.close()
            except Exception:
                pass


# ---------------------------------------------------------------------------
# 网关模式：浏览器跑在网关机器（PC / Linux 小主机，headless 无 GUI），
# ESP32 等嵌入式设备只通过 HTTP + 网关 Token 访问，不需要浏览器/豆包 Cookie。
# ---------------------------------------------------------------------------

_HTTP_REASONS = {
    200: "OK", 400: "Bad Request", 401: "Unauthorized", 404: "Not Found",
    405: "Method Not Allowed", 413: "Payload Too Large", 429: "Too Many Requests",
    500: "Internal Server Error", 502: "Bad Gateway",
}


async def _http_send(writer: Any, status: int, payload: dict) -> None:
    body = json.dumps(payload, ensure_ascii=False).encode("utf-8")
    head = (
        f"HTTP/1.1 {status} {_HTTP_REASONS.get(status, 'OK')}\r\n"
        "Content-Type: application/json; charset=utf-8\r\n"
        f"Content-Length: {len(body)}\r\n"
        "Connection: close\r\n"
        "Cache-Control: no-store\r\n"
        "\r\n"
    ).encode("ascii")
    writer.write(head + body)
    await writer.drain()


async def handle_gateway_client(reader: Any, writer: Any, gate: dict) -> None:
    try:
        try:
            raw_head = await asyncio.wait_for(reader.readuntil(b"\r\n\r\n"), timeout=15.0)
        except Exception:
            return
        try:
            lines = raw_head.decode("latin-1").split("\r\n")
            method, target, _version = lines[0].split(" ", 2)
            method = method.upper()
        except Exception:
            await _http_send(writer, 400, {"ok": False, "error": "bad request line"})
            return
        headers: dict[str, str] = {}
        for line in lines[1:]:
            if ":" in line:
                k, v = line.split(":", 1)
                headers[k.strip().lower()] = v.strip()

        body = b""
        if "content-length" in headers:
            try:
                n = int(headers["content-length"])
            except Exception:
                await _http_send(writer, 400, {"ok": False, "error": "bad content-length"})
                return
            if n < 0:
                await _http_send(writer, 400, {"ok": False, "error": "bad content-length"})
                return
            if n > 1_000_000:
                await _http_send(writer, 413, {"ok": False, "error": "request body too large (max 1 MB)"})
                return
            if n:
                try:
                    body = await asyncio.wait_for(reader.readexactly(n), timeout=30.0)
                except Exception:
                    await _http_send(writer, 400, {"ok": False, "error": "incomplete request body"})
                    return

        auth = headers.get("authorization", "")
        supplied = auth[7:].strip() if auth.lower().startswith("bearer ") else headers.get("x-gateway-token", "").strip()
        if not hmac.compare_digest(supplied.encode("utf-8"), gate["token"].encode("utf-8")):
            await _http_send(writer, 401, {"ok": False, "error": "unauthorized: send Authorization: Bearer <gateway token>"})
            return

        path = urlsplit(target).path
        if method == "GET" and path in ("/health", "/healthz"):
            await _http_send(writer, 200, {
                "ok": True, "login": gate["logged_in"], "busy": gate["lock"].locked(),
                "browser": gate["label"], "version": VERSION,
            })
            return
        if path != "/chat":
            await _http_send(writer, 404, {"ok": False, "error": "not found (use GET /health or POST /chat)"})
            return
        if method != "POST":
            await _http_send(writer, 405, {"ok": False, "error": "use POST /chat"})
            return

        try:
            payload = json.loads(body.decode("utf-8"))
        except Exception as e:
            await _http_send(writer, 400, {"ok": False, "error": f"invalid JSON body: {e}"})
            return
        if not isinstance(payload, dict):
            await _http_send(writer, 400, {"ok": False, "error": "JSON body must be an object"})
            return
        text = payload.get("text")
        if not isinstance(text, str) or not text.strip():
            await _http_send(writer, 400, {"ok": False, "error": "field 'text' must be a non-empty string"})
            return
        text = text.strip()
        if len(text) > 12000:
            await _http_send(writer, 400, {"ok": False, "error": "field 'text' too long (max 12000 chars)"})
            return
        raw_session = payload.get("session") or "default"
        if not isinstance(raw_session, str):
            await _http_send(writer, 400, {"ok": False, "error": "field 'session' must be a string"})
            return
        session = re.sub(r"[^A-Za-z0-9_.-]", "_", raw_session).strip(".")[:64] or "default"
        deep_raw = payload.get("deep_think", False)
        deep_think = (deep_raw.lower() in ("1", "true", "yes", "on")) if isinstance(deep_raw, str) else bool(deep_raw)
        include_thinking = bool(payload.get("include_thinking", False))

        async with gate["lock"]:
            sessions = gate["sessions"]
            ent = ensure_session(sessions, session)
            cid = ent.get("conversation_id") or None
            try:
                res = await gate["ui"].send(text, cid, deep_think)
            except CliError as e:
                err = str(e)
                status = 429 if ("710022002" in err or "710022004" in err or "频率限制" in err or "人机验证" in err) else 502
                await _http_send(writer, status, {"ok": False, "error": err, "session": session})
                return
            if res.conversation_id:
                ent["conversation_id"] = res.conversation_id
            ent["updated_at"] = int(time.time())
            ent["bot_id"] = gate["ui"].bot_id
            ent["deep_think"] = deep_think
            if not ent.get("title"):
                ent["title"] = text.replace("\n", " ")[:48]
            sessions["current"] = session
            save_sessions(sessions)
            reply = {
                "ok": True, "session": session, "answer": res.answer,
                "conversation_id": res.conversation_id,
            }
            if include_thinking:
                reply["thinking"] = res.thinking
            await _http_send(writer, 200, reply)
    except Exception as e:
        try:
            await _http_send(writer, 500, {"ok": False, "error": f"internal gateway error: {type(e).__name__}: {e}"})
        except Exception:
            pass
    finally:
        try:
            writer.close()
            await writer.wait_closed()
        except Exception:
            pass


async def cmd_serve(args: Any) -> int:
    token = (args.token or os.environ.get("DOUBAO_GATEWAY_TOKEN") or "").strip()
    generated = False
    if not token:
        token = secrets.token_urlsafe(24)
        generated = True
    if len(token) < 12:
        print("错误：网关 Token 至少 12 个字符。请用 --token 或 DOUBAO_GATEWAY_TOKEN 设置更强的值。", file=sys.stderr)
        return 2

    async_playwright = get_async_playwright()
    async with async_playwright() as pw:
        ctx, label = await launch_context(pw, headless=not args.headed)
        try:
            page = await get_first_page(ctx)
            await open_chat_page(page)
            if not await has_session_cookie(ctx):
                print(
                    "错误：网关浏览器未登录豆包。请先在能显示浏览器的机器上运行 `doubao-cli login`"
                    "（或临时用 `doubao-cli serve --headed` 登录），确认 login/doctor 通过后再启动 serve。",
                    file=sys.stderr,
                )
                return 3
            hooked = await wait_for_fetch_hook(page, 30.0)
            if not hooked:
                print("[warn] 未检测到页面 fetch 签名 hook，请求可能失败。", file=sys.stderr)
            ui = ChatUI(
                page, bot_id=args.bot_id, timeout=args.timeout, raw=args.raw,
                dump_events=args.dump_events, emit=False,
            )
            gate = {
                "token": token, "ui": ui, "lock": asyncio.Lock(), "sessions": load_sessions(),
                "label": label, "logged_in": True,
            }
            server = await asyncio.start_server(
                lambda r, w: handle_gateway_client(r, w, gate), host=args.host, port=args.port,
            )
            addrs = ", ".join(str(s.getsockname()) for s in (server.sockets or []))
            print(f"豆包网关已启动：http://{args.host}:{args.port}  （监听 {addrs}）")
            if generated:
                print(f"自动生成的网关 Token（只显示这一次，请保存）: {token}")
            else:
                print("网关 Token：使用已配置值（--token / DOUBAO_GATEWAY_TOKEN）")
            print("ESP32 只需保存网关 Token，不需要豆包 Cookie/API Key，也不需要浏览器。")
            if args.host not in ("127.0.0.1", "localhost", "::1"):
                print("注意：正在监听非回环地址；请确保局域网可信、防火墙只放行设备网段，并保管好 Token。")
            print("接口：GET /health，POST /chat；按 Ctrl+C 停止。")
            sys.stdout.flush()
            try:
                async with server:
                    await server.serve_forever()
            except (KeyboardInterrupt, asyncio.CancelledError):
                pass
            finally:
                server.close()
                try:
                    await server.wait_closed()
                except Exception:
                    pass
            return 0
        finally:
            try:
                await ctx.close()
            except Exception:
                pass


REPL_HELP = """
可用命令：
  /help                 显示本帮助
  /new                  开始一个新对话（清除当前会话 ID）
  /session [名字]       查看或切换本地会话
  /sessions             列出所有本地会话
  /deep on|off          开启/关闭深度思考（映射到网页版 need_deep_think）
  /think on|off         是否在 stderr 显示思考过程
  /id                   显示当前对话的 conversation_id
  /quit 或 /exit        退出
其他输入直接作为消息发送给豆包。Ctrl+C 可中断当前等待。
"""


async def cmd_chat(args: Any) -> int:
    sessions = load_sessions()
    name = args.session or "default"
    if args.new:
        sessions["sessions"][name] = {"conversation_id": None, "updated_at": int(time.time())}
    entry = ensure_session(sessions, name)

    cid: Optional[str]
    if args.conversation is not None:
        cid = args.conversation or None
    else:
        cid = entry.get("conversation_id") or None
    deep_think = True if args.deep_think else bool(entry.get("deep_think"))
    if args.no_deep_think:
        deep_think = False
    show_think = bool(args.show_think)

    prompt_text = " ".join(args.prompt).strip() if args.prompt else ""
    interactive = not prompt_text
    if interactive and not sys.stdin.isatty():
        print("错误：非交互环境请把问题作为参数传入，例如：doubao-cli chat \"你好\"", file=sys.stderr)
        return 2

    async_playwright = get_async_playwright()
    async with async_playwright() as pw:
        ctx, label = await launch_context(pw, headless=not args.headed)
        try:
            page = await get_first_page(ctx)
            await open_chat_page(page)
            if not await has_session_cookie(ctx):
                print(
                    "错误：未检测到豆包登录态。请先运行 `doubao-cli login` 在可见浏览器里登录；"
                    "若已登录仍报错，请检查 DOUBAO_CLI_HOME 是否一致。",
                    file=sys.stderr,
                )
                return 3
            hooked = await wait_for_fetch_hook(page, 30.0)
            if not hooked:
                print("[warn] 未检测到页面 fetch 签名 hook，请求可能被拒绝；可加 --headed 观察页面。", file=sys.stderr)

            ui = ChatUI(
                page, bot_id=args.bot_id, timeout=args.timeout, show_think=show_think,
                raw=args.raw, dump_events=args.dump_events,
            )

            def persist(title_source: Optional[str] = None) -> None:
                entry["conversation_id"] = cid
                entry["updated_at"] = int(time.time())
                entry["bot_id"] = args.bot_id
                entry["deep_think"] = bool(deep_think)
                if title_source and not entry.get("title"):
                    entry["title"] = title_source.replace("\n", " ")[:48]
                sessions["current"] = name
                save_sessions(sessions)

            if not interactive:
                try:
                    res = await ui.send(prompt_text, cid, deep_think)
                except CliError as e:
                    print(f"[错误] {e}", file=sys.stderr)
                    return 1
                cid = res.conversation_id
                persist(prompt_text)
                return 0

            print(f"豆包 Web CLI {VERSION} | 浏览器: {label} | 会话: {name} | conversation_id: {cid or '(新对话)'}")
            print("输入 /help 查看命令，/quit 退出。")
            while True:
                try:
                    line = await asyncio.to_thread(input, "你> ")
                except (EOFError, KeyboardInterrupt):
                    print()
                    break
                line = line.strip()
                if not line:
                    continue
                if line.startswith("/"):
                    raw_cmd = line[1:].strip()
                    cmd, _, arg = raw_cmd.partition(" ")
                    cmd = cmd.lower()
                    arg = arg.strip()
                    if cmd in ("quit", "exit", "q"):
                        break
                    if cmd in ("help", "h", "?"):
                        print(REPL_HELP)
                    elif cmd == "new":
                        cid = None
                        entry.pop("conversation_id", None)
                        entry.pop("title", None)
                        persist()
                        print("已开始新对话，下一条消息会创建新的 conversation_id。")
                    elif cmd == "session":
                        if not arg:
                            print(f"当前会话: {name} | conversation_id: {cid or '(新对话)'}")
                        else:
                            if "/" in arg or "\\" in arg:
                                print("会话名不能包含斜杠。")
                                continue
                            name = arg
                            entry = ensure_session(sessions, name)
                            cid = entry.get("conversation_id") or None
                            if not args.deep_think and not args.no_deep_think:
                                deep_think = bool(entry.get("deep_think", False))
                            sessions["current"] = name
                            save_sessions(sessions)
                            print(f"已切换到会话 {name} | conversation_id: {cid or '(新对话)'}")
                    elif cmd == "sessions":
                        print_sessions(sessions)
                    elif cmd == "deep":
                        if arg.lower() in ("on", "1", "true", "yes"):
                            deep_think = True
                        elif arg.lower() in ("off", "0", "false", "no"):
                            deep_think = False
                        persist()
                        print(f"深度思考: {'开' if deep_think else '关'}")
                    elif cmd == "think":
                        if arg.lower() in ("on", "1", "true", "yes"):
                            show_think = True
                        elif arg.lower() in ("off", "0", "false", "no"):
                            show_think = False
                        ui.show_think = show_think
                        print(f"显示思考过程: {'开' if show_think else '关'}")
                    elif cmd == "id":
                        print(cid or "(还没有 conversation_id)")
                    else:
                        print("未知命令。输入 /help 查看帮助。")
                    continue

                try:
                    res = await ui.send(line, cid, deep_think)
                except CliError as e:
                    print(f"\n[错误] {e}", file=sys.stderr)
                    continue
                cid = res.conversation_id
                persist(line)
            return 0
        finally:
            try:
                await ctx.close()
            except Exception:
                pass


def cmd_sessions(args: Any) -> int:
    data = load_sessions()
    if args.delete:
        if args.delete in data["sessions"]:
            data["sessions"].pop(args.delete)
            if data.get("current") == args.delete:
                data["current"] = None
            save_sessions(data)
            print(f"已删除本地会话记录: {args.delete}")
        else:
            print(f"没有名为 {args.delete} 的会话。")
        return 0
    if args.clear:
        data["sessions"] = {}
        data["current"] = None
        save_sessions(data)
        print("已清空本地会话记录（不会删除豆包云端历史）。")
        return 0
    print_sessions(data)
    return 0


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------

def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        prog="doubao-cli",
        description="非官方：用已登录的豆包网页会话在终端里对话（依赖 Playwright + 本机 Edge/Chrome）。",
    )
    p.add_argument("--version", action="version", version=f"doubao-cli {VERSION}")
    sub = p.add_subparsers(dest="command", required=True)

    pl = sub.add_parser("login", help="打开可见浏览器并登录豆包网页，保存登录态")
    pl.add_argument("--timeout", type=int, default=300, help="等待登录的秒数（默认 300）")
    pl.set_defaults(func=cmd_login)

    pc = sub.add_parser("chat", help="与豆包网页对话；不带 PROMPT 进入交互式 REPL")
    pc.add_argument("prompt", nargs="*", help="要发送的内容；省略则进入交互模式")
    pc.add_argument("-s", "--session", default="default", help="本地会话名（默认 default）")
    pc.add_argument("--new", action="store_true", help="忽略该会话已保存的 conversation_id，开启新对话")
    pc.add_argument("--conversation", default=None, help="直接指定网页版的 conversation_id（用于续聊网页里已有的对话）")
    pc.add_argument("--deep-think", action="store_true", help="开启深度思考（need_deep_think=1）")
    pc.add_argument("--no-deep-think", action="store_true", help="关闭该会话之前保存的深度思考开关")
    pc.add_argument("--show-think", action="store_true", help="把思考过程增量输出到 stderr")
    pc.add_argument("--headed", action="store_true", help="显示浏览器窗口（遇到人机验证时使用）")
    pc.add_argument("--bot-id", default=os.environ.get("DOUBAO_BOT_ID", DEFAULT_BOT_ID), help="bot_id（默认网页版豆包）")
    pc.add_argument("--timeout", type=float, default=300.0, help="等待回答的最大秒数（默认 300）")
    pc.add_argument("--raw", action="store_true", help="把每个 SSE 事件打印到 stderr（调试协议用）")
    pc.add_argument("--dump-events", default=None, metavar="FILE", help="把原始 SSE 事件追加保存为 JSONL")
    pc.set_defaults(func=cmd_chat)

    ps = sub.add_parser("sessions", help="查看/清理本地保存的会话映射")
    ps.add_argument("--delete", metavar="NAME", help="删除名为 NAME 的本地会话记录")
    ps.add_argument("--clear", action="store_true", help="清空所有本地会话记录")
    ps.set_defaults(func=cmd_sessions)

    pd = sub.add_parser("doctor", help="检查 Playwright、登录态和页面签名 hook 是否就绪")
    pd.add_argument("--headed", action="store_true", help="用可见浏览器运行检查")
    pd.set_defaults(func=cmd_doctor)

    pe = sub.add_parser("export-session", help="导出登录 Cookie/设备参数，供嵌入式设备无浏览器直连（不经过网关）")
    pe.add_argument("-o", "--output", default="doubao_session.json", help="输出会话文件（默认 doubao_session.json）")
    pe.add_argument("--headed", action="store_true", help="显示浏览器窗口（默认 headless）")
    pe.set_defaults(func=cmd_export_session)

    pv = sub.add_parser("serve", help="启动 HTTP 网关：headless 浏览器跑在网关机器，ESP32 等设备通过 HTTP 调用")
    pv.add_argument("--host", default="127.0.0.1", help="监听地址；局域网设备访问用 0.0.0.0（默认仅本机）")
    pv.add_argument("--port", type=int, default=8765, help="监听端口（默认 8765）")
    pv.add_argument("--token", default=None, help="网关访问 Token；默认取 DOUBAO_GATEWAY_TOKEN，否则随机生成并打印")
    pv.add_argument("--headed", action="store_true", help="显示浏览器窗口（默认 headless，无需 GUI/桌面）")
    pv.add_argument("--timeout", type=float, default=300.0, help="单次回答最大等待秒数（默认 300）")
    pv.add_argument("--bot-id", default=os.environ.get("DOUBAO_BOT_ID", DEFAULT_BOT_ID), help="bot_id")
    pv.add_argument("--raw", action="store_true", help="把 SSE 事件打印到网关的 stderr（调试）")
    pv.add_argument("--dump-events", default=None, metavar="FILE", help="把 SSE 事件追加保存为 JSONL")
    pv.set_defaults(func=cmd_serve)
    return p


def main(argv: Optional[list[str]] = None) -> int:
    for stream in (sys.stdout, sys.stderr):
        try:
            stream.reconfigure(errors="replace")  # type: ignore[attr-defined]
        except Exception:
            pass
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        return int(asyncio.run(args.func(args)) or 0)
    except KeyboardInterrupt:
        print("\n已中断。", file=sys.stderr)
        return 130
    except CliError as e:
        print(f"[错误] {e}", file=sys.stderr)
        return 1
    except Exception as e:  # 避免把完整 traceback 泼给普通用户
        if os.environ.get("DOUBAO_CLI_DEBUG"):
            raise
        print(f"[错误] {type(e).__name__}: {e}", file=sys.stderr)
        print("（设置环境变量 DOUBAO_CLI_DEBUG=1 可查看完整 traceback）", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())

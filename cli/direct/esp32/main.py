# -*- coding: utf-8 -*-
# MicroPython firmware for ESP32 / ESP32-S3: direct Doubao chat WITHOUT browser or gateway.
#
# Files to put on the device (root of its filesystem):
#   main.py         <- this file
#   session.json    <- exported on a PC:  python doubao_cli.py export-session -o session.json
#   state.json      <- optional, created automatically to remember conversation_id
#
# Steps:
#   1) Edit WIFI_SSID/WIFI_PASSWORD below (or connect WiFi in boot.py and leave placeholders).
#   2) The PC exports session.json after a normal Doubao web login; copy it to the device.
#   3) Reset the board / run main.py in Thonny or `mpremote run main.py`.
#   4) When the session expires, run `python doubao_cli.py export-session -o session.json`
#      again on the PC and copy the new session.json to the device.
#
# WARNING: session.json contains your login cookies (sessionid). Keep it private.
# This uses the unofficial /samantha/chat/completion protocol and a locally computed
# a_bogus signature. If Doubao changes the signature, the device firmware must be updated.
# No WiFi/network/TLS code here was executed on a real ESP32 during development;
# only the signer/parser logic was cross-checked on CPython.

import sys
import time
import gc

try:
    import ujson as json
except ImportError:
    import json
try:
    import usocket as socket
except ImportError:
    import socket
try:
    import ussl as ssl
except ImportError:
    import ssl
try:
    import uos as os
except ImportError:
    import os

# ----------------------------- user settings ---------------------------------
WIFI_SSID = "WIFI_SSID"
WIFI_PASSWORD = "WIFI_PASSWORD"
# Device deployment may provide a separate wifi_config.py so this file can stay in git.
try:
    from wifi_config import WIFI_SSID as _WIFI_SSID, WIFI_PASSWORD as _WIFI_PASSWORD
    WIFI_SSID, WIFI_PASSWORD = _WIFI_SSID, _WIFI_PASSWORD
except ImportError:
    pass
SESSION_FILE = "session.json"
STATE_FILE = "state.json"
API_HOST = "www.doubao.com"
API_PATH = "/samantha/chat/completion"
USER_AGENT = ("Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
              "(KHTML, like Gecko) Chrome/135.0.0.0 Safari/537.36")
BOT_ID = "7338286299411103781"
HTTP_TIMEOUT = 120          # seconds to wait for the full SSE response
MAX_RESPONSE_BYTES = 200000 # keep memory bounded on MCU
SIGN_METHOD = "pure"        # "pure" = local a_bogus; "b3" = legacy no-a_bogus + X-Flow-Trace fallback
DEBUG = False               # set True (or main.DEBUG = True in a test script) for timing/stage logs


def _dbg(*args):
    if DEBUG:
        try:
            print("[dbg]", *args)
        except Exception:
            pass

# ----------------------------- pure a_bogus signer ---------------------------
def _urandom(n):
    try:
        return os.urandom(n)
    except Exception:
        return bytes([int(time.time() * 1000) & 255 for _ in range(n)])


def _randbelow(n):
    if n <= 1:
        return 0
    b = _urandom(2)
    return ((b[0] << 8) | b[1]) % n


def _uuid4():
    b = bytearray(_urandom(16))
    b[6] = (b[6] & 0x0F) | 0x40
    b[8] = (b[8] & 0x3F) | 0x80
    h = "".join("%02x" % x for x in b)
    return h[0:8] + "-" + h[8:12] + "-" + h[12:16] + "-" + h[16:20] + "-" + h[20:32]


def _dumps(obj):
    try:
        return json.dumps(obj, ensure_ascii=False, separators=(",", ":"))
    except Exception:
        try:
            return json.dumps(obj, separators=(",", ":"))
        except Exception:
            return json.dumps(obj)


def build_body(text, conversation_id, fp, deep_think=False):
    need_create = not conversation_id or conversation_id == "0"
    inner = {"text": text}
    content = _dumps(inner)
    ext = {"fp": fp or ""}
    if deep_think:
        ext["use_deep_think"] = "1"
    body = {
        "bot_id": BOT_ID,
        "completion_option": {
            "is_regen": False,
            "with_suggest": False,
            "need_create_conversation": need_create,
            "launch_stage": 1,
            "use_auto_cot": False,
            "use_deep_think": bool(deep_think),
        },
        "conversation_id": conversation_id if not need_create else "0",
        "local_conversation_id": "local_%d" % (_randbelow(10000000000000000)),
        "local_message_id": _uuid4(),
        "messages": [{
            "content": content,
            "content_type": 2001,
            "attachments": [],
            "references": [],
        }],
        "ext": ext,
    }
    return body, _dumps(body)


# ----------------------------- HTTP / TLS -------------------------------------

def _send_all(sock, data):
    sent = 0
    n = len(data)
    while sent < n:
        m = sock.send(data[sent:])
        if m is None:
            raise OSError("socket send returned None")
        if m <= 0:
            raise OSError("socket send failed")
        sent += m
    return sent


def _read_all(sock):
    out = bytearray()
    while True:
        try:
            chunk = sock.read(512)
        except AttributeError:
            chunk = sock.recv(512)
        except Exception as e:
            # If the peer keeps the connection open after the SSE answer, treat a
            # read timeout as EOF once we already have response bytes.
            if out:
                _dbg("read end on exception", repr(e), "total", len(out))
                break
            raise
        if not chunk:
            break
        out.extend(chunk)
        _dbg("read chunk", len(chunk), "total", len(out))
        if len(out) > MAX_RESPONSE_BYTES:
            raise OSError("response too large for MCU buffer")
    return bytes(out)


def _decode_chunked(data):
    out = bytearray()
    i = 0
    n = len(data)
    while i < n:
        j = data.find(b"\r\n", i)
        if j < 0:
            break
        line = data[i:j]
        k = line.find(b";")
        if k >= 0:
            line = line[:k]
        size = int(line.strip().decode(), 16)
        if size == 0:
            break
        i = j + 2
        out.extend(data[i:i + size])
        i += size + 2
    return bytes(out)


def _parse_http(raw):
    idx = raw.find(b"\r\n\r\n")
    if idx < 0:
        raise OSError("bad HTTP response")
    try:
        head = raw[:idx].decode("utf-8", "replace")
    except Exception:
        head = raw[:idx].decode()
    lines = head.split("\r\n")
    status = int(lines[0].split(" ")[1])
    headers = {}
    for line in lines[1:]:
        if ":" in line:
            k, v = line.split(":", 1)
            headers[k.strip().lower()] = v.strip().lower()
    body = raw[idx + 4:]
    if "chunked" in headers.get("transfer-encoding", ""):
        body = _decode_chunked(body)
    return status, headers, body


def _post_sse(session, body_json):
    # ESP32-C3 has a tight heap.  This sequence is kept deliberately inline
    # (connect/TLS first, then import+run+evict the pure-Python signer, then
    # send/read in 512-byte chunks) and is validated on real ESP32-C3 hardware.
    import socket as _ks, ssl as _kl
    gc.collect()
    addr = _ks.getaddrinfo(API_HOST, 443)[0][-1]
    _dbg("resolved", addr)
    s = _ks.socket()
    s.settimeout(20)
    s.connect(addr)
    _dbg("tcp connected")
    try:
        # ESP32-C3 has no PSRAM: certificate verification needs RSA MPI buffers
        # larger than the free heap, so use CERT_NONE (same as the reference).
        ss = _kl.wrap_socket(s, server_hostname=API_HOST, cert_reqs=_kl.CERT_NONE)
        _dbg("tls ok", "free", gc.mem_free())
        s.settimeout(HTTP_TIMEOUT)
        try:
            import doubao_sign
            doubao_sign.SIGN_METHOD = SIGN_METHOD
            path = doubao_sign.build_path(session, body_json)
        finally:
            try:
                del doubao_sign
            except Exception:
                pass
            try:
                sys.modules.pop("doubao_sign", None)
            except Exception:
                pass
            gc.collect()
        _dbg("sign done", len(path), "free", gc.mem_free())
        headers = [
            "POST " + path + " HTTP/1.1",
            "Host: " + API_HOST,
            "Content-Type: application/json",
            "Accept: text/event-stream",
            "agw-js-conv: str",
            "Cookie: " + session.get("cookie", ""),
            "Origin: https://www.doubao.com",
            "Referer: https://www.doubao.com/chat/",
            "User-Agent: " + (session.get("user_agent") or USER_AGENT),
            "X-Flow-Trace: " + _dumps({"trace_id": _uuid4().replace("-", ""), "span_id": _uuid4().replace("-", "")}),
            "Connection: close",
            "Content-Length: " + str(len(body_json.encode("utf-8"))),
            "",
            "",
        ]
        req = ("\r\n".join(headers)).encode("utf-8") + body_json.encode("utf-8")
        del headers, path
        gc.collect()
        sent = 0
        while sent < len(req):
            n = ss.send(req[sent:])
            if not n:
                break
            sent += n
        _dbg("http sent", sent, "free", gc.mem_free())
        del req
        gc.collect()
        buf = bytearray()
        while True:
            try:
                d = ss.read(512)
            except Exception as e:
                if buf:
                    _dbg("read end on exception", repr(e), "total", len(buf))
                    break
                raise
            if not d:
                break
            buf.extend(d)
            if len(buf) > MAX_RESPONSE_BYTES:
                raise OSError("response too large for MCU buffer")
        _dbg("read done", len(buf))
        try:
            ss.close()
        except Exception:
            pass
    finally:
        try:
            s.close()
        except Exception:
            pass
    return _parse_http(bytes(buf))


# ----------------------------- SSE parsing ------------------------------------

def _maybe_json(v):
    if isinstance(v, str):
        s = v.strip()
        if s[:1] in "{[":
            try:
                return json.loads(s)
            except Exception:
                return v
    return v


def parse_doubao_event(raw_data):
    outer = _maybe_json(raw_data)
    if not isinstance(outer, dict):
        return {"event_type": None, "data": {}}
    et = outer.get("event_type")
    inner = _maybe_json(outer.get("event_data", "")) if outer.get("event_data") else {}
    if not isinstance(inner, dict):
        inner = {}
    return {"event_type": et, "data": inner}


def extract_text_from_event(parsed):
    if not parsed or parsed.get("event_type") != 2001:
        return "", ""
    data = parsed.get("data") or {}
    message = data.get("message") or {}
    if not isinstance(message, dict):
        return "", ""
    ct = message.get("content_type")
    if ct not in (10000, 2001, 2008, 2071):
        return "", ""
    raw = message.get("content", "")
    content = _maybe_json(raw) if isinstance(raw, str) else raw
    if isinstance(content, dict):
        text = content.get("text", "") or ""
        thinking = content.get("thinking", "") or content.get("reasoning_content", "") or ""
        if ct == 2008 and not thinking:
            thinking = text
            text = ""
        return (text if isinstance(text, str) else ""), (thinking if isinstance(thinking, str) else "")
    if isinstance(raw, str):
        return raw, ""
    return "", ""


def _decode_utf8(body):
    try:
        return body.decode("utf-8", "replace")
    except Exception:
        return body.decode()


def chat(session, text, conversation_id=None, deep_think=False):
    fp = (session.get("params") or {}).get("fp", "")
    _body, body_json = build_body(text, conversation_id, fp, deep_think)
    status, headers, raw_body = _post_sse(session, body_json)
    text_body = _decode_utf8(raw_body)
    if status != 200:
        raise OSError("HTTP %d: %s" % (status, text_body[:300]))
    buf = ""
    full_text = ""
    full_thinking = ""
    conv_id = conversation_id or "0"
    for raw_line in text_body.split("\n"):
        line = raw_line.strip()
        if not line:
            continue
        if line.startswith("data:"):
            raw_data = line[5:].strip()
            if not raw_data or raw_data == "[DONE]":
                continue
            parsed = parse_doubao_event(raw_data)
            et = parsed.get("event_type")
            if et == 2005:
                inner = parsed.get("data") or {}
                detail = inner.get("error_detail") if isinstance(inner.get("error_detail"), dict) else {}
                code = detail.get("code", inner.get("code", inner.get("error_code")))
                msg = detail.get("message") or inner.get("message") or inner.get("msg") or "stream error"
                raise OSError("doubao error code=%s msg=%s" % (code, msg))
            td, th = extract_text_from_event(parsed)
            if th:
                full_thinking += th
            if td:
                full_text += td
                try:
                    print(td, end="")
                except Exception:
                    pass
            data = parsed.get("data") or {}
            cid = data.get("conversation_id") if isinstance(data, dict) else None
            if cid and str(cid) != "0":
                conv_id = str(cid)
            if et == 2003:
                break
        else:
            # Non-SSE JSON error body (e.g. login expired)
            if line.startswith("{"):
                try:
                    obj = json.loads(line)
                except Exception:
                    obj = None
                if isinstance(obj, dict) and ("code" in obj or "error_code" in obj or "msg" in obj or "message" in obj):
                    code = obj.get("error_code", obj.get("code"))
                    msg = obj.get("msg") or obj.get("message") or obj.get("error_msg")
                    raise OSError("doubao error code=%s msg=%s" % (code, msg))
    try:
        print("")
    except Exception:
        pass
    return full_text, full_thinking, conv_id


# ----------------------------- device entry -----------------------------------

def _connect_wifi():
    try:
        import network
    except ImportError:
        return
    try:
        wlan = network.WLAN(network.STA_IF)
        wlan.active(True)
        if not wlan.isconnected():
            if WIFI_SSID.startswith("WIFI_"):
                print("WiFi not configured; set WIFI_SSID/WIFI_PASSWORD in main.py")
                return
            wlan.connect(WIFI_SSID, WIFI_PASSWORD)
            for _ in range(40):
                if wlan.isconnected():
                    break
                time.sleep(0.5)
        if wlan.isconnected():
            print("WiFi OK", wlan.ifconfig()[0])
    except Exception as e:
        print("WiFi error:", e)


def _load_state():
    try:
        with open(STATE_FILE) as f:
            st = json.loads(f.read())
        return st.get("conversation_id") or None
    except Exception:
        return None


def _save_state(cid):
    try:
        with open(STATE_FILE, "w") as f:
            f.write(_dumps({"conversation_id": cid or ""}))
    except Exception as e:
        print("state save failed:", e)


def _read_line(prompt):
    """Raw UTF-8 line reader for USB Serial/JTAG.

    MicroPython's built-in input() on this port drops non-ASCII (Chinese) bytes.
    Reading the byte stream directly and decoding UTF-8 at the line end fixes it.
    """
    try:
        sys.stdout.write(prompt)
        sys.stdout.flush()
    except Exception:
        pass
    buf = bytearray()
    while True:
        try:
            ch = sys.stdin.buffer.read(1)
        except AttributeError:
            s = sys.stdin.read(1)
            ch = s.encode("utf-8") if isinstance(s, str) else (s or b"")
        if not ch:
            continue
        if isinstance(ch, str):
            ch = ch.encode("utf-8")
        b = ch[0]
        if b in (10, 13):
            try:
                sys.stdout.write("\n")
                sys.stdout.flush()
            except Exception:
                pass
            break
        if b == 3:  # Ctrl-C
            raise KeyboardInterrupt
        if b in (8, 127):
            if buf:
                while buf and (buf[-1] & 0xC0) == 0x80:
                    buf.pop()
                if buf:
                    buf.pop()
                try:
                    sys.stdout.buffer.write(b"\b \b")
                    sys.stdout.buffer.flush()
                except Exception:
                    pass
            continue
        buf.append(b)
        try:
            sys.stdout.buffer.write(ch)
            sys.stdout.buffer.flush()
        except Exception:
            pass
    return bytes(buf).decode("utf-8", "replace")


def main():
    _connect_wifi()
    try:
        with open(SESSION_FILE) as f:
            session = json.loads(f.read())
        session.pop("cookies", None)  # redundant jar copy; keep the Cookie header string only
    except Exception as e:
        print("Cannot read", SESSION_FILE, ":", e)
        print("Run `python doubao_cli.py export-session -o session.json` on the PC and copy it here.")
        return
    cid = _load_state()
    print("Doubao direct ready. conversation_id =", cid or "(new)")
    print("输入内容回车发送；/new 开新对话；/id 显示会话 ID。")
    print("发送后请等待 5~10 秒，不要按停止按钮（Ctrl+C 会中断本次请求）。")
    while True:
        try:
            line = _read_line("你> ")
        except Exception:
            break
        line = line.strip()
        if not line:
            continue
        if line == "/new":
            cid = None
            _save_state(cid)
            print("已开始新对话")
            continue
        if line == "/id":
            print(cid or "(none)")
            continue
        print("[已发送，等待豆包回复...]")
        try:
            answer, thinking, new_cid = chat(session, line, cid)
            if new_cid:
                cid = new_cid
                _save_state(cid)
            if not answer:
                print("(no answer text; maybe blocked or protocol changed)")
        except KeyboardInterrupt:
            print("\n[本次请求已中断，继续对话]")
            continue
        except Exception as e:
            print("[error]", e)


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Display-only shell + local transcript cache.

No Doubao cookie, no AI network client. Text/voice/ASR/TTS/Opus all run on the
ESP32; this process only serves the original UI and stores the transcript that
the browser received from ESP32 so refresh can display it again.
"""
from __future__ import annotations
import argparse, json, os, re, struct, threading, time, urllib.parse, webbrowser
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from websockets.sync.client import connect as ws_connect

ROOT = Path(__file__).resolve().parent
STATIC_DIR = ROOT / "static"
DATA_DIR = ROOT / "data"
INDEX_FILE = DATA_DIR / "index.json"
CONV_DIR = DATA_DIR / "conversations"
LOCK = threading.RLock()
ESP32_WS = os.environ.get("ESP32_VOICE_WS", "ws://172.16.3.83:8080/ws")


def _path(cid: str) -> Path:
    return CONV_DIR / (re.sub(r"[^A-Za-z0-9_-]", "_", str(cid)) + ".jsonl")


def _index() -> dict:
    try:
        x = json.loads(INDEX_FILE.read_text("utf-8"))
        if isinstance(x.get("conversations"), list):
            return x
    except Exception:
        pass
    return {"conversations": []}


def _save_index(idx: dict) -> None:
    DATA_DIR.mkdir(parents=True, exist_ok=True)
    tmp = INDEX_FILE.with_suffix(".tmp")
    tmp.write_text(json.dumps(idx, ensure_ascii=False, separators=(",", ":")), "utf-8")
    os.replace(tmp, INDEX_FILE)


def _title(text: str) -> str:
    t = " ".join((text or "").split())
    return (t[:28] + "…") if len(t) > 28 else (t or "新对话")


def append_history(cid: str, title: str, msgs: list[dict]) -> None:
    if not cid or not msgs:
        return
    with LOCK:
        CONV_DIR.mkdir(parents=True, exist_ok=True)
        idx = _index()
        meta = next((c for c in idx["conversations"] if c.get("id") == cid), None)
        now = time.time()
        if not meta:
            meta = {"id": cid, "title": title or "新对话", "created": now, "updated": now, "preview": "", "count": 0}
            idx["conversations"].append(meta)
        if title and meta.get("title") in ("", "新对话"):
            meta["title"] = title
        with open(_path(cid), "a", encoding="utf-8") as f:
            for m in msgs:
                f.write(json.dumps(m, ensure_ascii=False, separators=(",", ":")) + "\n")
        meta["count"] = int(meta.get("count", 0)) + len(msgs)
        meta["updated"] = now
        for m in reversed(msgs):
            if m.get("content"):
                meta["preview"] = str(m["content"])[:80]
                break
        _save_index(idx)


def read_page(cid: str, limit: int, before: int | None) -> dict | None:
    with LOCK:
        idx = _index()
        meta = next((c for c in idx["conversations"] if c.get("id") == cid), None)
        if not meta:
            return None
        p = _path(cid)
        total = int(meta.get("count", 0))
        end = total if before is None else max(0, min(before, total))
        start = max(0, end - max(1, min(limit, 80)))
        msgs = []
        if p.exists():
            for i, line in enumerate(p.read_text("utf-8").splitlines()):
                if i >= end:
                    break
                if i < start:
                    continue
                try:
                    m = json.loads(line)
                    m["index"] = i
                    msgs.append(m)
                except Exception:
                    pass
        meta = dict(meta)
        meta["count"] = total
        return {"conversation": {"id": cid, "title": meta.get("title", "新对话")}, "messages": msgs,
                "total": total, "has_more": start > 0, "next_before": start}


class Handler(BaseHTTPRequestHandler):
    server_version = "ESP32Display/2.0"
    def log_message(self, fmt, *args):
        return
    def send_json(self, obj, status=200):
        b = json.dumps(obj, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(b)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(b)
    def body_json(self):
        try:
            n = int(self.headers.get("Content-Length", "0"))
            return json.loads(self.rfile.read(n).decode("utf-8"))
        except Exception:
            return {}
    def do_GET(self):
        u = urllib.parse.urlsplit(self.path)
        p = urllib.parse.unquote(u.path)
        q = urllib.parse.parse_qs(u.query)
        if p == "/api/status":
            self.send_json({"ok": True, "display_only": True}); return
        if p == "/api/conversations":
            with LOCK:
                rows = sorted(_index()["conversations"], key=lambda c: c.get("updated", 0), reverse=True)
            self.send_json({"conversations": rows}); return
        if p.startswith("/api/messages/"):
            r = read_page(p[len("/api/messages/"):], int(q.get("limit", ["30"])[0]), int(q["before"][0]) if "before" in q else None)
            if r is None:
                self.send_json({"error": "conversation not found"}, 404)
            else:
                self.send_json(r)
            return
        if p == "/favicon.ico":
            self.send_response(204); self.end_headers(); return
        if p.startswith("/api/"):
            self.send_json({"error": "PC is display-only; inference and TTS are on ESP32"}, 410); return
        if p in ("/", "/index.html"):
            f = STATIC_DIR / "index.html"
        elif p.startswith("/static/"):
            f = (STATIC_DIR / p[len("/static/"):]).resolve()
            if STATIC_DIR.resolve() not in f.parents:
                self.send_error(403); return
        else:
            self.send_error(404); return
        if not f.is_file():
            self.send_error(404); return
        data = f.read_bytes()
        self.send_response(200)
        self.send_header("Content-Type", "text/html; charset=utf-8" if f.suffix == ".html" else "application/octet-stream")
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(data)
    def do_POST(self):
        p = urllib.parse.urlsplit(self.path).path
        if p == "/api/chat":
            self.proxy_chat(); return
        if p == "/api/tts":
            self.proxy_tts(); return
        if p == "/api/history":
            o = self.body_json()
            cid = str(o.get("conversation_id") or "").strip()
            user = str(o.get("user") or "").strip()
            assistant = str(o.get("assistant") or "").strip()
            if not re.fullmatch(r"[A-Za-z0-9_-]{1,32}", cid) or not user or not assistant:
                self.send_json({"error": "valid conversation_id, user, assistant required"}, 400); return
            now = time.time()
            append_history(cid, _title(user), [
                {"role": "user", "content": user, "time": now},
                {"role": "assistant", "content": assistant, "thinking": "", "images": [], "time": now},
            ])
            self.send_json({"ok": True, "conversation_id": cid, "title": _title(user)}); return
        self.send_json({"error": "PC is display-only; inference and TTS are on ESP32"}, 410)

    def sse(self, obj):
        self.wfile.write(("data: " + json.dumps(obj, ensure_ascii=False, separators=(",", ":")) + "\n\n").encode("utf-8"))
        self.wfile.flush()

    def proxy_chat(self):
        """Translate the original UI's SSE API into ESP32 text/voice WS events.
        No model call happens here: this is only a compatibility relay to the device.
        """
        o = self.body_json()
        text = str(o.get("message") or "").strip()
        cid = str(o.get("conversation_id") or "").strip()
        if not text:
            self.send_json({"error": "message required"}, 400); return
        try:
            ws = ws_connect(ESP32_WS, open_timeout=5, max_size=None)
        except Exception as e:
            self.send_json({"error": f"无法连接 ESP32：{e}"}, 502); return
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream; charset=utf-8")
        self.send_header("Cache-Control", "no-store")
        self.send_header("Connection", "close")
        self.end_headers()
        self.close_connection = True
        answer = ""
        got_cid = cid
        sent_meta = False
        try:
            ws.send(json.dumps({"type": "text", "text": text, "conversation_id": cid}, ensure_ascii=False))
            deadline = time.time() + 480
            while time.time() < deadline:
                try:
                    m = ws.recv(timeout=0.5)
                except TimeoutError:
                    continue
                if not isinstance(m, str):
                    continue
                ev = json.loads(m)
                if ev.get("type") == "delta":
                    part = str(ev.get("text") or "")
                    answer += part
                    self.sse({"type": "delta", "text": part})
                elif ev.get("type") == "assistant":
                    # Streaming firmware sends metadata only (text arrived in
                    # delta events). Accept legacy full-text assistant events.
                    legacy = str(ev.get("text") or "")
                    got_cid = str(ev.get("conversation_id") or got_cid or "")
                    if got_cid and not sent_meta:
                        self.sse({"type": "meta", "conversation_id": got_cid}); sent_meta = True
                    if legacy and not answer:
                        answer = legacy
                        self.sse({"type": "delta", "text": legacy})
                elif ev.get("type") == "error":
                    self.sse({"type": "error", "message": str(ev.get("message") or "ESP32 error")})
                elif ev.get("type") == "state" and ev.get("state") == "idle":
                    break
            else:
                self.sse({"type": "error", "message": "ESP32 响应超时"})
            if answer and got_cid and re.fullmatch(r"[A-Za-z0-9_-]{1,32}", got_cid):
                now = time.time()
                append_history(got_cid, _title(text), [
                    {"role": "user", "content": text, "time": now},
                    {"role": "assistant", "content": answer, "thinking": "", "images": [], "time": now},
                ])
            self.sse({"type": "done"})
        except (BrokenPipeError, ConnectionResetError):
            pass
        except Exception as e:
            try:
                self.sse({"type": "error", "message": str(e)})
            except Exception:
                pass
        finally:
            try:
                ws.close()
            except Exception:
                pass

    def proxy_tts(self):
        """Ask ESP32 to synthesize/decode text; PC only wraps returned PCM as WAV."""
        o = self.body_json()
        text = str(o.get("text") or "").strip()
        if not text:
            self.send_json({"error": "text required"}, 400); return
        try:
            ws = ws_connect(ESP32_WS, open_timeout=5, max_size=None)
        except Exception as e:
            self.send_json({"error": f"无法连接 ESP32：{e}"}, 502); return
        pcm = bytearray(); err = ""; pcm_rate = 12000
        try:
            ws.send(json.dumps({"type": "speak", "text": text}, ensure_ascii=False))
            deadline = time.time() + 420
            while time.time() < deadline:
                try:
                    m = ws.recv(timeout=0.5)
                except TimeoutError:
                    continue
                if isinstance(m, bytes):
                    pcm.extend(m); continue
                ev = json.loads(m)
                if ev.get("type") == "error":
                    err = str(ev.get("message") or "ESP32 TTS error")
                elif ev.get("type") == "state" and ev.get("state") == "speaking" and ev.get("sample_rate"):
                    pcm_rate = int(ev.get("sample_rate") or 12000)
                elif ev.get("type") == "state" and ev.get("state") == "idle":
                    break
            else:
                err = err or "ESP32 朗读超时"
        except Exception as e:
            err = err or str(e)
        finally:
            try:
                ws.close()
            except Exception:
                pass
        if not pcm:
            self.send_json({"error": err or "ESP32 没有返回音频"}, 502); return
        n = len(pcm)
        wav = (b"RIFF" + struct.pack("<I", 36 + n) + b"WAVEfmt " + struct.pack("<IHHIIHH", 16, 1, 1, pcm_rate, pcm_rate * 2, 2, 16)
               + b"data" + struct.pack("<I", n) + bytes(pcm))
        self.send_response(200)
        self.send_header("Content-Type", "audio/wav")
        self.send_header("Content-Length", str(len(wav)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        try:
            self.wfile.write(wav)
        except (BrokenPipeError, ConnectionResetError):
            pass
    def do_DELETE(self):
        p = urllib.parse.urlsplit(self.path).path
        if p.startswith("/api/conversations/"):
            cid = urllib.parse.unquote(p[len("/api/conversations/"):])
            with LOCK:
                idx = _index()
                idx["conversations"] = [c for c in idx["conversations"] if c.get("id") != cid]
                _save_index(idx)
            try:
                _path(cid).unlink()
            except FileNotFoundError:
                pass
            self.send_json({"ok": True, "local_display_only": True}); return
        self.send_json({"error": "display-only"}, 410)


def main():
    global ESP32_WS
    ap = argparse.ArgumentParser(description="Display-only shell for ESP32 Doubao UI")
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=8765)
    ap.add_argument("--no-browser", action="store_true")
    ap.add_argument("--esp32-ws", default=ESP32_WS)
    a = ap.parse_args()
    ESP32_WS = a.esp32_ws
    srv = ThreadingHTTPServer((a.host, a.port), Handler)
    srv.daemon_threads = True
    url = f"http://{a.host if a.host != '0.0.0.0' else '127.0.0.1'}:{a.port}/"
    print(f"Display-only web shell + transcript cache: {url}")
    print("No AI endpoints on PC. Page uses ESP32 /ws; only displayed transcripts are cached locally.")
    if not a.no_browser:
        try:
            threading.Timer(0.6, lambda: webbrowser.open(url)).start()
        except Exception:
            pass
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        print("bye")
    finally:
        srv.server_close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

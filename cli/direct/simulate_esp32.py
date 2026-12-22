#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Run the exact ESP32 MicroPython firmware script (`esp32/main.py`) on a PC.

This is a stand-in for flashing an ESP32: it injects minimal MicroPython-style
module shims (`ujson`, `usocket`, `ussl`, `uos`) into sys.modules, then loads
`esp32/main.py` via importlib and calls its `chat()` / state helpers.  All
signing, HTTP framing, chunked decoding and SSE parsing are done by the SAME
code that runs on the device; only the TLS socket wrapper is provided by the
PC simulator (MicroPython's ussl on ESP32 provides the same `wrap_socket`).

Example:
  python direct/simulate_esp32.py session.json --state sim_state.json "你好"
  python direct/simulate_esp32.py session.json --state sim_state.json "继续刚才的话题"
"""
from __future__ import annotations

import argparse
import importlib.util
import json
import os
import ssl
import sys
import types


def install_micropython_shims() -> None:
    # ujson / uos / usocket map to CPython stdlib for this simulator.
    import json as _json
    import os as _os
    import socket as _socket
    sys.modules.setdefault('ujson', _json)
    sys.modules.setdefault('uos', _os)
    sys.modules.setdefault('usocket', _socket)

    class _USSL:
        CERT_NONE = ssl.CERT_NONE

        @staticmethod
        def wrap_socket(sock, server_hostname=None, **kwargs):
            ctx = ssl.create_default_context()
            return ctx.wrap_socket(sock, server_hostname=server_hostname)

    sys.modules['ussl'] = _USSL


def load_firmware_module():
    here = os.path.dirname(os.path.abspath(__file__))
    esp32_dir = os.path.join(here, 'esp32')
    if esp32_dir not in sys.path:
        sys.path.insert(0, esp32_dir)
    path = os.path.join(here, 'esp32', 'main.py')
    spec = importlib.util.spec_from_file_location('doubao_esp32_main_sim', path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def main() -> int:
    ap = argparse.ArgumentParser(description='PC simulator for the ESP32 MicroPython direct-chat firmware (uses real HTTPS).')
    ap.add_argument('session', help='session JSON (e.g. exported by export-session)')
    ap.add_argument('prompt', nargs='*', help='message to send; omit to read lines from stdin')
    ap.add_argument('--state', default='sim_state.json', help='file remembering conversation_id (like state.json on the device)')
    ap.add_argument('--conversation', default=None, help='override conversation_id for this run')
    ap.add_argument('--new', action='store_true', help='ignore saved conversation_id and start a new conversation')
    ap.add_argument('--deep-think', action='store_true')
    ap.add_argument('--method', choices=['pure', 'b3'], default=None, help='override SIGN_METHOD')
    ap.add_argument('--save-raw', default=None, help='optional: write raw HTTP response body for debugging')
    args = ap.parse_args()

    with open(args.session, encoding='utf-8') as f:
        session = json.load(f)
    install_micropython_shims()
    fw = load_firmware_module()
    if args.method:
        fw.SIGN_METHOD = args.method
    print(f'[sim] loaded direct/esp32/main.py; SIGN_METHOD={fw.SIGN_METHOD}; session_cookie_len={len(session.get("cookie", ""))}', file=sys.stderr)

    cid = None
    if args.conversation is not None:
        cid = args.conversation or None
    elif not args.new:
        cid = fw._load_state() if os.path.exists(args.state) else None
        if args.state != fw.STATE_FILE:
            # fw._load_state uses STATE_FILE; read the requested state path explicitly
            try:
                cid = json.loads(open(args.state, encoding='utf-8').read()).get('conversation_id') or None
            except Exception:
                cid = None
    if args.new:
        cid = None

    prompts = [' '.join(args.prompt).strip()] if args.prompt else []
    if not prompts and not sys.stdin.isatty():
        prompts = [line.strip() for line in sys.stdin.read().splitlines() if line.strip()]

    rc = 0
    for text in prompts:
        print(f'你> {text}')
        try:
            if args.save_raw:
                # monkeypatch only for optional raw debugging capture
                original_post = fw._post_sse
                def capture(session_, body_json):
                    result = original_post(session_, body_json)
                    try:
                        open(args.save_raw, 'wb').write(result[2])
                    except Exception:
                        pass
                    return result
                fw._post_sse = capture
            answer, thinking, new_cid = fw.chat(session, text, cid, args.deep_think)
            if new_cid:
                cid = new_cid
                with open(args.state, 'w', encoding='utf-8') as f:
                    f.write(fw._dumps({'conversation_id': cid}))
            if not answer:
                print('[sim] no answer text extracted'); rc = 1
            else:
                print(f'[sim] answer_chars={len(answer)} thinking_chars={len(thinking)} conversation_id={cid}', file=sys.stderr)
        except Exception as e:
            print(f'[sim error] {type(e).__name__}: {e}', file=sys.stderr)
            rc = 1
            break
    return rc


if __name__ == '__main__':
    raise SystemExit(main())

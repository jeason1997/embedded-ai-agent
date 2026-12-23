"""A terminal front end for the firmware's /ws protocol."""

from __future__ import annotations

import argparse
import inspect
import ipaddress
import json
import os
import re
import sys
import time
from collections.abc import Iterable, Iterator
from urllib.parse import urlsplit

from websockets.exceptions import WebSocketException
from websockets.sync.client import ClientConnection, connect


LAN = tuple(map(ipaddress.IPv4Network, ("10.0.0.0/8", "172.16.0.0/12", "192.168.0.0/16")))


def device_url(url: str) -> str:
    match = re.fullmatch(r"ws://([0-9.]+):8080/ws", url)
    if match:
        address = ipaddress.IPv4Address(match[1])
        if any(address in subnet for subnet in LAN):
            return url
    raise ValueError("请使用 ws://<设备的局域网 IPv4 地址>:8080/ws")


def open_device(url: str) -> ClientConnection:
    # Recent versions support system proxies and default keepalive pings.
    # The firmware accepts direct LAN connections and short-lived turns.
    params = inspect.signature(connect).parameters
    options = {key: None for key in ("proxy", "ping_interval") if key in params}
    return connect(device_url(url), open_timeout=5, close_timeout=2, compression=None,
                   max_size=64 * 1024, **options)


def conversation_id(value: str) -> str:
    if not isinstance(value, str) or not re.fullmatch(r"[a-zA-Z0-9_-]{0,63}", value):
        raise ValueError("会话 ID 应为不超过 63 个字母、数字、下划线或连字符")
    return value


def text_frame(text: str, cid: str, image_url: str | None = None) -> str:
    if not text.strip() or "\0" in text or len(text.encode()) > 1800:
        raise ValueError("消息不能为空、包含 NUL 或超过 1800 个 UTF-8 字节")
    frame = {"type": "text", "text": text, "conversation_id": conversation_id(cid), "tts": False}
    if image_url is not None:
        # Forward a reference only. The terminal never requests image data.
        parts = urlsplit(image_url)
        if (not image_url.startswith("https://") or not parts.hostname or parts.username is not None
                or re.search(r"[\s\x00-\x1f\x7f]", image_url) or len(image_url.encode()) > 768):
            raise ValueError("图片需要不含登录信息、最长 768 个 UTF-8 字节的 HTTPS URL")
        frame["image_url"] = image_url
    payload = json.dumps(frame, ensure_ascii=False, separators=(",", ":"))
    if len(payload.encode()) > 4096:
        raise ValueError("JSON 编码后消息超过设备的 4096 字节帧上限")
    return payload


def parse_event(raw: str | bytes) -> dict:
    if not isinstance(raw, str):
        raise ValueError("文本会话收到意外二进制帧")
    event = json.loads(raw)
    if not isinstance(event, dict) or not isinstance(event.get("type"), str):
        raise ValueError("无法识别设备消息")
    if event["type"] == "error":
        raise ValueError(event.get("message") or "设备处理失败")
    return event


def check_capabilities(info: dict, *required: str) -> None:
    if info["type"] != "capabilities" or not all(
        isinstance(info.get(key), str) and info[key] for key in ("device", "provider")
    ):
        raise ValueError("设备未返回能力信息，请确认设备地址和固件版本")
    for feature in required:
        if info.get(feature) is not True:
            raise ValueError(f"当前设备配置不支持 {feature}")


def capabilities(ws: ClientConnection, *required: str) -> dict:
    ws.send('{"type":"capabilities"}')
    info = parse_event(ws.recv(timeout=5))
    check_capabilities(info, *required)
    return info


def events(ws: ClientConnection) -> Iterator[dict]:
    deadline = time.monotonic() + 240
    while (remaining := deadline - time.monotonic()) > 0:
        yield parse_event(ws.recv(timeout=remaining))
    raise TimeoutError("等待设备完成回复超时")


def show_reply(stream: Iterable[dict]) -> str:
    received_text = False
    cid = None
    for event in stream:
        kind = event["type"]
        if kind == "assistant":
            cid = conversation_id(event.get("conversation_id", ""))
        if kind == "delta" or (kind == "assistant" and not received_text):
            part = event.get("text")
            if isinstance(part, str) and part:
                # Device replies are untrusted terminal output.
                print(re.sub(r"[\x00-\x08\x0b-\x1f\x7f-\x9f]", "", part), end="", flush=True)
                received_text = True
        if kind == "state" and event.get("state") == "idle":
            if received_text and cid is not None:
                print()
                return cid
            break
    raise ValueError("设备未返回完整的文字回答")


def chat(url: str, text: str, cid: str, image_url: str | None = None) -> str:
    request = text_frame(text, cid, image_url)
    with open_device(url) as ws:
        required = ("text", "image") if image_url is not None else ("text",)
        capabilities(ws, *required)
        ws.send(request)
        return show_reply(events(ws))


def repl(url: str, cid: str) -> None:
    print("/new 新对话，/id 查看会话 ID，/quit 退出", file=sys.stderr)
    while True:
        try:
            text = input("你> ").strip()
        except EOFError:
            return
        if text == "/quit":
            return
        if text == "/new":
            cid = ""
        elif text == "/id":
            print(cid or "无会话 ID", file=sys.stderr)
        elif text:
            cid = chat(url, text, cid)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="通过局域网连接 Embedded AI Agent 设备")
    parser.add_argument("--device-ws", default=os.getenv("DEVICE_WS") or os.getenv("ESP32_VOICE_WS"),
                        help="ws://<设备 IPv4 地址>:8080/ws，也可设置 DEVICE_WS")
    commands = parser.add_subparsers(dest="command", required=True)
    commands.add_parser("info", help="查询设备与 AI 能力")
    talk = commands.add_parser("chat", help="发送消息，省略消息时进入交互模式")
    talk.add_argument("text", nargs="?")
    talk.add_argument("--conversation", default="", help="继续指定的会话")
    talk.add_argument("--image-url", help="随单条消息发送 HTTPS 图片地址")
    args = parser.parse_args(argv)
    if not args.device_ws:
        parser.error("请用 --device-ws 或 DEVICE_WS 指定真实设备地址")
    try:
        url = device_url(args.device_ws)
        if args.command == "info":
            with open_device(url) as ws:
                print(json.dumps(capabilities(ws), ensure_ascii=False, indent=2))
        elif args.text is not None:
            cid = chat(url, args.text, args.conversation, args.image_url)
            if cid:
                print(f"conversation_id={cid}", file=sys.stderr)
        elif args.image_url is not None:
            parser.error("--image-url 需要同时提供消息文本")
        else:
            repl(url, conversation_id(args.conversation))
        return 0
    except (OSError, WebSocketException, ValueError) as exc:
        print(f"设备交互失败，{exc}", file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        return 130


if __name__ == "__main__":
    sys.exit(main())

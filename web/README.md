# ESP32 豆包 Web 展示端

保留原版聊天界面、历史与控件。**所有 AI、语音识别、语音合成和 Opus 解码都在 ESP32-C3 上运行**；本目录没有豆包账号客户端，也不加载 `har_session.json`。

## 启动

```powershell
cd F:\DeepSeek\embedded-ai-agent\web
pip install -r requirements.txt
python -X utf8 server.py --no-browser
```

打开 `http://127.0.0.1:8765/`。设备默认地址 `ws://172.16.3.83:8080/ws`，不同时可用 `--esp32-ws ws://<esp-ip>:8080/ws` 启动，或给页面地址加 `?esp=ws://<esp-ip>:8080/ws`。

## 后端职责

- `server.py`：仅负责原版静态页、`data/` 历史展示缓存以及协议转发。原版 `POST /api/chat` 转成 ESP32 WebSocket `{"type":"text","text":...,"conversation_id":...}`，把 ESP32 返回的真实文本/会话 ID 转成原版 SSE `meta/delta/error/done`；`POST /api/tts` 转成 ESP32 `{"type":"speak","text":...}`，把 ESP32 回传的 24 kHz PCM 仅加 WAV 头后交给原版播放按钮。没有任何豆包域名请求、Cookie 或模型调用。
- `static/index.html`：原版 HTML/CSS/DOM 保持不变，只在脚本末尾追加 67 行语音事件绑定。空输入框的原麦克风按钮按需直连 ESP32 `/ws`：先发 `start`，收到 `listening` 才打开真实浏览器麦克风，发送 16 kHz/480 样本/960 B PCM，停止时刷尾块再发 `stop`；实时播放 ESP32 返回的 24 kHz PCM。每轮结束关闭语音 WS，避免与文字转发争用通知 fd；语音超时自动取消；最终转写/回答写入显示缓存。
- `static/audio_debug.html`：早期底层调试页，仅保留兼容，不是正常入口。
- `start.cmd`：Windows 启动脚本。

## 数据与隐私

`data/index.json` 与 `data/conversations/*.jsonl` 只是已显示消息的本机缓存，已由 `.gitignore` 排除；真正的会话上下文保存在 ESP32 NVS 的 `conv_id` 及豆包服务端。同一会话的文本、语音、朗读由 ESP32 串行处理。浏览器麦克风需要安全上下文（`http://127.0.0.1:8765/` 的 localhost）。

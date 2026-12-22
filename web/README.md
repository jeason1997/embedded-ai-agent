# Web Debug Frontend

浏览器调试入口，用于验证豆包 Provider 的聊天、图像生成、代码块、长会话分页、远端 TTS，以及 `static/audio_debug.html` 的浏览器音频桥。

> 最终产品运行在 ESP32 固件中；本目录不是豆包专属运行时，后续 Provider（DeepSeek/GPT 等）由 `cli/providers/` 接入，Web 只作为调试前端。

## 启动

```powershell
cd F:\DeepSeek\embedded-ai-agent\web
pip install -r requirements.txt
python -X utf8 server.py --session <你的 har_session.json>
```

默认打开 `http://127.0.0.1:8765/`。会话文件在本地注入，**不在仓库中**；也可用环境变量 `DOUBAO_SESSION`。

## 文件

- `server.py`：HTTP/SSE 服务、豆包 Provider 调试接口、会话 JSONL 分页、voicegenie 远端 TTS 调试、豆包侧会话删除。依赖 `../cli/direct` 中的直连签名代码。
- `static/index.html`：聊天界面、自动图像技能、代码块折叠/着色/流式、历史分页、TTS 播放。
- `static/audio_debug.html`：浏览器麦克风/扬声器 ↔ ESP32 `ws://<esp-ip>:8080/ws` 的 PCM 调试页（当前 ESP32 端是回环，待接 ASR/TTS/Opus）。
- `start.cmd`：Windows 启动脚本。

## 数据与隐私

`data/` 保存本地会话历史，已在 `.gitignore` 中排除；Cookie 只在本地会话文件里，不进入仓库。Web 端无登录认证，只建议本机或可信局域网使用。

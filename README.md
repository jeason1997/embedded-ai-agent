# Embedded AI Agent

面向嵌入式设备的 AI 智能体工程：**ESP32 是当前验证平台，不是豆包专用项目**。代码按“核心固件 + 可替换 AI Provider + 可替换音频前端 + 调试前端”组织；当前只接入豆包，后续在同一工程里扩展 DeepSeek、GPT 等 Provider。

> 当前状态（如实）：ESP32 原生固件的豆包文字对话（串口）已验证；Web 调试端的豆包文字、图像、远端 TTS、长会话分页、代码块已实现并验证；ESP32 已加入 Web 音频 WebSocket 通道与 libopus/libogg，但目前 `/ws` 还是 PCM 回环，**ESP32 端的豆包 ASR/TTS 实时核心尚未接入完成**。

## 目录结构

```text
embedded-ai-agent/
├─ cli/                          # PC 端直连客户端、纯算 a_bogus、模拟器、测试
│  └─ direct/
│     ├─ doubao_direct.py        # 当前豆包 Provider 的直连客户端
│     ├─ doubao_signer.py        # 豆包纯算签名（与设备端 a_bogus.c 对照）
│     ├─ esp32/                  # 早期 MicroPython 原型（保留参考）
│     └─ esp32_idf/              # 原生 ESP-IDF 固件工程（当前主力）
├─ web/                          # 浏览器调试前端（PC 访问入口，不是最终产品）
│  ├─ server.py                  # HTTP/SSE/会话/TTS 调试服务（依赖 cli/direct）
│  └─ static/
│     ├─ index.html              # 聊天 / 图像 / 代码块 / 历史分页
│     └─ audio_debug.html        # 浏览器麦克风/扬声器 ↔ ESP32 音频桥调试页
├─ docs/                         # 架构、Provider/音频前端规划
└─ README.md
```

## 设计边界

### 1. 嵌入式是核心
- 最终运行形态是无界面 ESP32 固件（当前验证板：ESP32-C3，4 MB Flash，无 PSRAM）。
- 音频输入/输出要抽象为“前端”：
  - **I2S 前端**：板载 I2S 麦克风采集、I2S 功放输出（最终独立运行）。
  - **Web 前端**：浏览器只当麦克风和扬声器，采集 16 kHz 单声道 PCM / 播放 ESP32 回传的 PCM；不代替 ESP32 做 ASR、TTS 或 Opus 解码。
- 目标是同一份固件核心支持两种前端，不再写两套豆包流程。

### 2. AI Provider 可替换
当前只实现豆包（网页直连协议：纯算 `a_bogus`、`/samantha/chat/completion`、voicegenie ASR/TTS）。后续 DeepSeek、GPT 或其他模型作为新的 Provider 加入，不把“豆包”写死为项目边界。

- PC 侧：`cli/direct/` 目前是豆包 Provider；后续可在 `cli/providers/` 增加 `deepseek`、`openai` 等，实现统一接口。
- 固件侧：豆包协议/签名目前集中在 `a_bogus.c`、`app_main.c` 的 Provider 相关代码；后续把它们收口到 `provider_doubao`，通过统一 `ai_provider` 接口对接 ASR/TTS/Chat。
- 详见 `docs/ARCHITECTURE.md`。

### 3. Web 只是调试入口
`web/` 用于验证交互、协议和 ESP32 音频通道，不是最终依赖。浏览器前端最终只保留 UI/音频 I/O 能力；生产形态由 ESP32 独立完成。

## 当前已实现

### Web 调试端
- 深色聊天界面、文字流式输出、会话历史与长会话分页。
- 自动图像生成技能（`content_type: 2009`），当前对话内继续生成，多图 2 列网格。
- 代码块折叠、基础语法着色、流式代码块。
- 长会话分页：JSONL 按页读取，前端最多保留 60 条消息。
- 每条 AI 回复下的豆包远端 TTS 播放（读取自己账号会话历史里的 message_id 等字段，经 voicegenie WebSocket 获取 Ogg Opus 音频；仅作调试参考）。
- `static/audio_debug.html`：浏览器真实麦克风 PCM → ESP32 `/ws` → 浏览器 PCM 输出的回环验证页。

### ESP32 原生固件（`cli/direct/esp32_idf`）
- ESP-IDF v5.3.5，ESP32-C3，4 MB Flash，无 PSRAM。
- WiFi 连接、SNTP 校时、串口实时中文交互（UTF-8、回显、退格、代码块等）。
- 豆包直连：纯 C `a_bogus`（与 Python 实现逐字节比对）、HTTP SSE 文字对话、图像技能。
- `esp_http_server` WebSocket 音频入口：`ws://<esp-ip>:8080/ws`，当前是二进制 PCM 回环（480 样本/960 字节/30 ms，16 kHz 单声道）。
- `libopus 1.3.1`、`libogg 1.3.5` 已作为固件组件接入并编译通过。

### 待完成（明确未完成）
1. ESP32 端豆包 voicegenie ASR WebSocket 客户端（实时 PCM 上行、结果解析）。
2. 识别文字 → 现有豆包对话 → 回答文字。
3. ESP32 端 voicegenie TTS WebSocket 客户端（Ogg Opus 分片）。
4. ESP32 板端 Ogg 解复用 + `opus_decode`，PCM 实时回传 `/ws` 给浏览器。
5. I2S 音频前端（麦克风采集 + 功放输出）替换 Web 回环。
6. DeepSeek / GPT 等 Provider 的统一接口与实现。

已抓包确认的协议（供后续固件实现）：
- ASR：`wss://frontier-audio-web-ws.doubao.com/api/v2/sami/voicegenie`，`StartSession(request_type=3)`，`TaskRequest` 携带 640 字节 PCM（16 kHz/20 ms）帧，返回 `ASRResponse`。
- TTS：同一 voicegenie WebSocket，`StartSession/StartTTS`，`TTSResponse` 返回 Ogg Opus（`OggS`）分片，`TTSEnded` 结束。

## 快速使用

### Web 调试端

```powershell
cd F:\DeepSeek\embedded-ai-agent\web
pip install -r requirements.txt
python -X utf8 server.py --session <你的 har_session.json>
```

默认 `http://127.0.0.1:8765/`。会话文件由 `cli/doubao_cli.py export-session` 在本地导出，**不进入仓库**。

音频桥调试页：`http://127.0.0.1:8765/static/audio_debug.html`，默认连接 `ws://172.16.3.83:8080/ws`（按固件串口打印的 IP 修改）。

### ESP32 固件

```powershell
cd F:\DeepSeek\embedded-ai-agent\cli\direct\esp32_idf
copy main\device_config.example.h main\device_config.h
# 在本地 device_config.h 填入 WiFi、Cookie、设备参数；该文件被 .gitignore 排除，绝不提交
idf.py set-target esp32c3
idf.py build
idf.py -p COM4 flash monitor
```

`components/opus`、`components/ogg` 会在构建时从随仓库携带的 tar 包解压。`sdkconfig` 与 `build/` 是本地生成产物，不提交。

## 安全约定

仓库中**不包含**：
- 豆包 Cookie / `har_session.json` / `device_session.json`
- WiFi SSID/密码、`wifi_credentials.json`
- `main/device_config.h` 中的任何本地密钥
- DPAPI 加密数据、`.env`、会话历史 `data/`、生成的音频/截图
- 本地构建产物 `build/`、`sdkconfig`

提交前请用 `git grep -nE 'sessionid=|Cookie|WIFI_SSID|WIFI_PASSWORD'` 自查；任何凭据请用环境变量或本地未跟踪文件注入。

## 历史与来源

- 原生固件初版与 PC 直连客户端由本项目逐步实现；早期 `cli/direct/esp32/` 是 MicroPython 原型。
- Web 前端布局/交互参考了 `F:\Codex\ESP32-Agent\web\index.html`；参考项目不在本仓库内。
- 当前仓库名/目录名不再使用 `doubao-web` 作为项目边界；豆包只是第一个 Provider。

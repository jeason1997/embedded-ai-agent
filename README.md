# Embedded AI Agent

面向嵌入式设备的 AI 智能体工程：**ESP32 是当前验证平台，不是豆包专用项目**。代码按“核心固件 + 可替换 AI Provider + 可替换音频前端 + 调试前端”组织；当前只接入豆包，后续在同一工程里扩展 DeepSeek、GPT 等 Provider。

> 当前状态（如实）：**主网页保留原版界面与历史，所有 AI 推理、语音识别和语音解码只由真实 ESP32-C3 执行。** `http://127.0.0.1:8765/` 由 `web/server.py` 提供原版页面、历史展示缓存与兼容协议转发（不加载豆包 Cookie、不连接豆包）。原版文字 API `/api/chat` 由后端转发成 ESP32 `/ws` 的 `{"type":"text"}`，`/api/tts` 转发成 `{"type":"speak"}` 并把 ESP32 回传的 PCM 仅封装为 WAV；原版空输入框的麦克风按钮通过 ESP32 `/ws` 直接传 16 kHz PCM、接收 24 kHz PCM。默认 `AUDIO_I2S_ENABLED 0`；接好 INMP441+MAX98357A 并设为 `1` 后仍支持板载 `/talk`（实物尚未验证）。

## 目录结构

```text
embedded-ai-agent/
├─ cli/                          # PC 端直连客户端、纯算 a_bogus、模拟器、测试
│  └─ direct/
│     ├─ doubao_direct.py        # 当前豆包 Provider 的直连客户端
│     ├─ doubao_signer.py        # 豆包纯算签名（与设备端 a_bogus.c 对照）
│     ├─ esp32/                  # 早期 MicroPython 原型（保留参考）
│     └─ esp32_idf/              # 原生 ESP-IDF 固件工程（当前主力）
├─ web/                          # 浏览器展示壳（无任何 AI/会话/TTS 后端）
│  ├─ server.py                  # 原版页面 + 历史缓存；/api/chat、/api/tts 仅转发到 ESP32，无豆包客户端
│  └─ static/
│     ├─ index.html              # 原版布局/CSS/按钮不变；末尾仅追加 ESP32 语音事件绑定（67 行）
│     └─ audio_debug.html        # 旧版底层调试页，不再是使用入口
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

### 3. Web 只是显示与输入/输出前端
网页文字继续调用原有 `/api/chat`（保持原版界面零改动），由本机后端翻译成 ESP32 `/ws` 的 `{"type":"text","text":"...","conversation_id":"..."}`；ESP32 调豆包、返回真实 conversation_id/文本，并在板端 TTS。原版每条回复的朗读按钮 `/api/tts` 转成 `{"type":"speak","text":"..."}`，ESP32 完成 TextTTS+Opus 解码，后端只把 PCM 封装为 WAV 给浏览器播放。麦克风按钮直接连 ESP32 `/ws`：`{"type":"start"}` + 16 kHz PCM + `{"type":"stop"}`；ESP32 做 ASR/对话/TTS/解码。PC 不加载登录 Cookie、不连任何豆包接口。历史来自本机 `web/data` 的显示缓存；旧 `F:\DeepSeek\doubao-web\data` 未被修改。

## 当前已实现

### Web 展示端（原版界面 + ESP32 后端）
- 原版深浅色布局、标题、输入框、麦克风/发送按钮、侧栏、历史分页均保留；只增加事件绑定，不添加任何可见提示或控件。
- `/api/chat` 兼容转发到 ESP32 文本处理：`thinking` → `assistant` → 板端 `speaking` + PCM → `idle`；后端转成原版 SSE `meta/delta/error/done`，完成后才把已显示问答写入本机历史缓存。
- `/api/tts` 仅作为 ESP32 `speak` 的 WAV 封装代理；PC 无 TTS/ASR/LLM 代码、无账号依赖。原版历史 `/api/conversations`、`/api/messages/<cid>` 读取 `web/data` JSONL。
- 麦克风按钮按需连接 ESP32（空闲即关闭，避免与文字转发争用通知 fd）；语音由 ESP32 发送 `state/partial/transcript/assistant/delta/error` 与单声道 S16LE PCM（当前输出 12 kHz，`speaking.sample_rate` 动态告知，前端按该采样率建 AudioBuffer）。1 秒初始抖动缓冲；watchdog 自动取消恢复；掉 WiFi 自动重连，60 秒仍离线自重启。

### ESP32 原生固件（`cli/direct/esp32_idf`）
- ESP-IDF v5.3.5，ESP32-C3，4 MB Flash，无 PSRAM。
- WiFi 连接、SNTP 校时、串口实时中文交互（UTF-8、回显、退格、代码块等）。
- 豆包直连：纯 C `a_bogus`（与 Python 实现逐字节比对）、HTTP SSE 文字对话、图像技能。
- voicegenie 实时语音（`voicegenie*.c`）：`StartTask → StartSession(request_type=3) → TaskRequest(PCM)` 流式 ASR，`request_type=5` 的纯文本 `BidirectionalTTS/EndTTS`，自动处理心跳、TaskRequest 序号与错误事件。真实 C3 上每 16 个 20 ms 帧合并为一个 10,240 B `TaskRequest`（实测服务端接受 2,560–10,240 B 批量，避免小 TLS 记录吞吐不足）；TTS 接收缓冲按单帧长度动态扩容（实测短句在单个 `TTSResponse` 中返回约 8.4 KiB Ogg）。
- 板端 Ogg/Opus 解码：逐页流式解析、处理 OpusHead pre_skip，固定点 libopus 解码为单声道 PCM；短句/长回答统一走逐句流式，不缓存整篇音频。
- **有界流式语音流水线（`voice_engine.c`）**：豆包 SSE 的每个文字增量即时经 WS `delta` 发给浏览器；同一条带内 HTTPS 与 TTS WSS 不能同时驻留 C3（会 mbedtls alloc fail），所以增量同时写入独立 `tts_spool` 数据分区。HTTPS 结束释放 TLS 后，固定 181 B 句子缓冲从 flash 分块读取→过滤 Markdown 标记→按标点/最大 180 B 切句→每句独立 TextTTS→libopus 解码→完整二进制 WebSocket 帧按约 1.25×实时速率发送，发送后立即复用句子缓冲。最终 assistant 事件只带 conversation_id，全文由浏览器累积的 delta 得到；`web/server.py` 把 delta 转为原版 SSE 并累积保存显示历史。
- 分区：3 MiB factory + 960 KiB `tts_spool`（0x310000..0x400000）；回答全文不占 ESP32 堆。TTS 会话结束即释放其 TLS/RX 缓冲；2 路 TLS 不重叠。为给 lwIP 留足 TX 空间，voicegenie TX 缓冲按请求大小动态分配（TTS 约2 KiB，ASR TaskRequest 才增长到约12 KiB），HTTPD WebSocket 开 TCP_NODELAY，WiFi 关闭省电。
- `esp_http_server` WebSocket：`ws://<esp-ip>:8080/ws`。语音上行16 kHz PCM；下行单声道 S16LE PCM当前12 kHz（`speaking.sample_rate`），浏览器/后端按事件采样率播放或封装 WAV。文字下行是 `delta` 流式增量；实测约300汉字回答9句全部 `ended=1 failed=0`，全文完整显示、58.5 s音频到 `idle`。
- 板载 I2S 前端：INMP441（32-bit 左slot、16 kHz）采集，能量门限 + 尾音静音自动断句，MAX98357A（16-bit 立体声帧、24 kHz）播放；引脚和门限全部在 `device_config.h` 配置，默认示例引脚见 [docs/VOICE.md](docs/VOICE.md)。
- 串口命令：`/talk` 开始一轮板载语音对话，`/stop` 提前结束采集；原有文字输入、`/new`、`/id` 保留。
- 构建使用自定义 3 MiB factory 分区（`partitions.csv`）；**默认 `AUDIO_I2S_ENABLED 0`，即浏览器 `/ws` 作为虚拟麦克风/扬声器，无需接 I2S 硬件**。以后接上 INMP441/MAX98357A，把该宏改为 `1` 即可同时保留 Web 前端并启用板载 `/talk`。实测 C3 上 Web 单轮最低剩余堆约 37–55 KiB（解码器/Ogg 接收同时存在时）；每轮结束全部回收，连续短句与两遍长句多轮无泄漏。

### 待完成 / 后续
1. 当前设备未接 I2S，已用 Web 虚拟前端实测；以后按 [docs/VOICE.md](docs/VOICE.md) 接线后再回归板载 I2S 录音/播放，并按实际麦克风灵敏度调 `I2S_MIC_SPEECH_THRESHOLD`、`I2S_SPEAKER_VOLUME`。
2. 离线唤醒词、回声消除与全双工打断（当前 `/talk` 与 Web 前端均为按轮次、半双工）。
3. DeepSeek / GPT 等 Provider 的统一接口与实现。
4. 非官方 voicegenie 协议随豆包改版可能失效，长期稳定运行建议切官方 API。

已实现并验证的协议：
- ASR：`wss://frontier-audio-web-ws.doubao.com/api/v2/sami/voicegenie`，`StartTask` → `TaskStarted`，`StartSession(request_type=3)` → `SessionStarted`；`TaskRequest`（protobuf field 7，640 字节 PCM = 16 kHz/20 ms，`seq_id` 从 1 递增），`ASRResponse.results[0]` 取 `text` 与 `is_interim`，`EndASR → ASREnded`，最后 `FinishSession`。
- TTS：同一 WebSocket，`StartSession(request_type=5)`（`ogg_opus`/24 kHz/32 kbps），发送 `BidirectionalTTS({"text":"..."})` + `EndTTS`；`TTSResponse` 的 field 8 为 Ogg Opus 字节流（每页约 1 个 Opus 包），`TTSEnded` 结束。
- 实时探针实测：ASR 对 PCM 样本返回“你好，这是一次语音合成测试。”；同一文本的 TextTTS 返回 13,740 字节 Ogg/Opus，主机固定点 libopus 解码为 63,684 个 24 kHz 样本。

## 快速使用

### Web 调试端

```powershell
cd F:\DeepSeek\embedded-ai-agent\web
python -X utf8 server.py --no-browser
```

默认 `http://127.0.0.1:8765/`。它只是静态展示壳，**不需要也不接受 har_session.json**；豆包凭据只保留在 ESP32 的本地 `device_config.h` 固件中。

浏览器打开 `http://127.0.0.1:8765/` 后，页面只连 `ws://172.16.3.83:8080/ws`；设备 IP 不同时打开 `http://127.0.0.1:8765/?esp=ws://<esp-ip>:8080/ws`。也可直接打开 ESP32 自带的 `http://<esp-ip>:8080/`（文字可用；麦克风需要浏览器安全上下文，因此推荐 localhost 的展示壳或 HTTPS 反代）。

### ESP32 固件

```powershell
cd F:\DeepSeek\embedded-ai-agent\cli\direct\esp32_idf
copy main\device_config.example.h main\device_config.h
# 在本地 device_config.h 填入 WiFi、Cookie、设备参数；该文件被 .gitignore 排除，绝不提交
# 默认 AUDIO_I2S_ENABLED 0：浏览器充当虚拟麦克风/扬声器；接好 I2S 硬件后再改为 1 并核对引脚
del sdkconfig -ErrorAction SilentlyContinue   # 从旧版升级时让新的分区表/WS 缓冲配置生效
idf.py set-target esp32c3
idf.py build
idf.py -p COM4 flash monitor
```

构建时 `components/opus` 会从随仓库携带的 tar 包解压（`components/ogg` 仍随仓库保留，语音解码路径已改用轻量 Ogg 页解析器以节省 C3 内存）。`sdkconfig` 与 `build/` 是本地生成产物，不提交。新分区表把 factory app 扩到 3 MiB；若曾烧录旧固件，直接 `idf.py -p COM4 flash` 会同时写新分区表。

启动后：
- 浏览器文字和语音（当前默认，无需接 I2S）：打开 `http://127.0.0.1:8765/`，输入文字后发送，或点底部麦克风按钮→说话→再点红色按钮停止发送。浏览器只当显示、输入和虚拟麦克风/扬声器；文字对话、ASR、TextTTS 和 Opus 解码全部由 ESP32 完成，电脑服务器不参与。
- 板载语音（接好 INMP441+MAX98357A 并把 `AUDIO_I2S_ENABLED` 设为 `1` 重新编译后）：串口输入 `/talk`，对麦克风说话，停顿约 0.9 秒后自动结束采集；也可 `/stop` 提前结束。识别→对话→TTS 解码→功放播放全在 ESP32 上完成。把 `AUDIO_I2S_AUTO_LISTEN` 设为 `1` 可每轮播报结束后自动再次监听。
- 接线、音频格式、内存与测试边界见 [docs/VOICE.md](docs/VOICE.md)。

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

# ESP32 豆包实时语音链路

本文对应原生固件 `cli/direct/esp32_idf`。当前实现让 ESP32-C3 自己完成：

```text
浏览器 /ws 虚拟麦克风（当前默认，无需 I2S 硬件）
  30 ms/480 samples/960 B 分块（停止时刷尾块），或 I2S INMP441 真实麦克风（可选）
  16 kHz / mono / S16LE，20 ms = 320 samples = 640 B
        │
        ▼  WSS voicegenie: StartTask → StartSession(request_type=3)
  TaskRequest(field 7=16×640=10240 B PCM, seq_id=1,2,3…) → ASRResponse
        │  interim / final transcript
        ▼  app_doubao_chat_stream()（a_bogus + HTTPS SSE 增量回调）
  每个 delta：立即经 /ws 文本帧发给浏览器显示 + 顺序写入 tts_spool flash 分区
  （不保留整篇回答 RAM；HTTPS 结束并释放后，固定 181 B 句子缓冲分块读回）
        │  过滤 Markdown 标记/括号 → 标点或 180 B 上限切句 → 立即合成该句
        ▼  WSS voicegenie: StartSession(request_type=5) 每句独立会话
  BidirectionalTTS({"text":"当前这一句…"}) + EndTTS
        │  TTSResponse(field 8=Ogg Opus pages) … TTSEnded
        ▼
  ogg_opus_decoder.c：逐页 Ogg/Opus + libopus 固定点解码；句子缓冲立刻复用
        │  单声道 S16LE，当前 12 kHz（speaking.sample_rate 动态告知），扣除 pre_skip
        ├─► /ws 完整二进制帧（约1.25×实时速率，前端1s初始抖动缓冲）
        └─► MAX98357A I2S 功放（串口 /talk 发起的可选硬件轮次）
```

一次语音轮次内 ASR WebSocket、文字 HTTPS、TTS WebSocket **严格串行**，每阶段结束即释放 TLS/客户端对象。C3 没有 PSRAM，因此没有把三条 TLS 连接或 Ogg 解码与 HTTP 对象叠在一起。

## 1. 配置

从 `cli/direct/esp32_idf/main/device_config.example.h` 复制为 `main/device_config.h`（已被 `.gitignore` 排除），填写原有 WiFi / Cookie / 设备参数。语音相关宏：

| 宏 | 默认示例 | 说明 |
|---|---|---|
| `DOUBAO_UID` | `""` | 留空时从 `DOUBAO_COOKIE` 中提取 `__tea__ug__uid`；导出完整 Cookie 即可 |
| `DOUBAO_TTS_SPEAKER` | `zh_female_taozi_conversation_v4_wvae_bigtts` | 豆包网页 TTS 音色 |
| `AUDIO_I2S_ENABLED` | `0` | 默认使用浏览器 `/ws` 作为虚拟麦克风/扬声器（当前未接 I2S 的板子无需改引脚）。接好 INMP441+MAX98357A 后改为 `1` 即可同时保留 `/ws` 并启用 `/talk`（旧配置缺该宏时也默认 0） |
| `AUDIO_I2S_AUTO_LISTEN` | `0` | `1` 时 `/talk` 或上一轮 I2S 播报结束后自动再次监听，形成连续对话 |
| `I2S_MIC_BCLK_GPIO` / `I2S_MIC_WS_GPIO` / `I2S_MIC_DIN_GPIO` | `4` / `5` / `6` | INMP441 的 SCK / WS / SD（SD 接 ESP32 DIN） |
| `I2S_SPK_BCLK_GPIO` / `I2S_SPK_WS_GPIO` / `I2S_SPK_DOUT_GPIO` | `7` / `10` / `20` | MAX98357A 的 BCLK / LRC / DIN（DIN 接 ESP32 DOUT） |
| `I2S_MIC_SPEECH_THRESHOLD` | `220` | 开始说话门限：320 个 int16 样本的 RMS；尾音静音使用门限的一半做迟滞 |
| `I2S_MIC_SILENCE_MS` | `900` | 说话后连续静音多久自动发送 `EndASR` |
| `I2S_MIC_START_TIMEOUT_MS` | `8000` | `/talk` 后多久没检测到语音就取消本轮 |
| `I2S_SPEAKER_VOLUME` | `80` | 软件音量百分比（0–100，写 I2S 前限幅） |

> 引脚只是示例默认值，**必须按实际接线修改**。GPIO 2/8/9 是 C3 启动配置脚，GPIO 18/19 是 USB，示例避开了它们；不同板卡的可用引脚/板载外设可能不同。`I2S_NUM_0` 上 RX 与 TX 交替初始化，因为 ESP32-C3 只有一个 I2S 控制器。

## 2. 接线参考

### INMP441（I2S MEMS 麦克风）

| INMP441 | ESP32-C3 | 说明 |
|---|---|---|
| VDD | 3.3 V | 模块电压按实物规格 |
| GND | GND | 与功放共地 |
| L/R | GND | 选择左声道；固件配置 32-bit 左 slot |
| WS | `I2S_MIC_WS_GPIO`（示例 GPIO5） | 字选择 |
| SCK | `I2S_MIC_BCLK_GPIO`（示例 GPIO4） | 位时钟 |
| SD | `I2S_MIC_DIN_GPIO`（示例 GPIO6） | 麦克风数据进 ESP32 |

固件以 16 kHz、32-bit slot 读取 INMP441（24-bit 数据左对齐），右移 16 位得到 int16 PCM。若实测板载底噪高/说话触发不了，先看启动日志中的 `rms=` 注释，再把 `I2S_MIC_SPEECH_THRESHOLD` 调到介于静音和说话之间；若距离较远识别不清，可减小阈值但注意防误触发。

### MAX98357A（I2S 功放）

| MAX98357A | ESP32-C3 | 说明 |
|---|---|---|
| VIN | 5 V（按模块要求） | 大音量时不要从 3.3 V LDO 拉峰值电流 |
| GND | GND | 与麦克风、ESP32 共地 |
| SD / shutdown | 悬空或按模块使能 | 模块默认上拉使能即可 |
| BCLK | `I2S_SPK_BCLK_GPIO`（示例 GPIO7） | 位时钟 |
| LRC | `I2S_SPK_WS_GPIO`（示例 GPIO10） | 左右时钟/WS |
| DIN | `I2S_SPK_DOUT_GPIO`（示例 GPIO20） | ESP32 数据进功放 |
| Speaker +/- | 扬声器 | 差分输出 |

固件把单声道 24 kHz PCM 复制到左右声道，以 16-bit 立体声帧写入 I2S；每个样本乘 `I2S_SPEAKER_VOLUME/100` 并饱和限幅。`i2s_channel_write` 返回只表示 DMA 已排队，关闭前固件额外等待 100 ms 让尾音播完。

## 3. 运行方式

### 3.1 板载独立语音（I2S）

烧录后串口出现 `/talk` 提示。输入并回车：

```text
/talk
[voice] speech detected (rms=...), streaming to Doubao
[asr] ASR result ...: 今天天气怎么样
... 豆包文字回答 ...
[voice] TTS finished: ended=1 failed=0 pages=... packets=... samples=...
```

`/talk` 后等到开始检测语音的 60 ms 预卷会被一起送入 ASR；停顿约 `I2S_MIC_SILENCE_MS`（默认 900 ms）自动结束，最长 25 s（与服务端 `voice_max_seconds` 一致）。可随时 `/stop`；无语音 8 s 自动退出并提示。识别为空/失败不会触发 TTS。

以上为接好硬件的可选模式；当前没有 I2S 硬件时保持 `AUDIO_I2S_ENABLED 0`，直接使用 3.2 的 Web 虚拟音频前端，固件同样在 ESP32 上完成 ASR、对话、TTS 与 Opus 解码，浏览器只替代麦克风/扬声器。设置 `AUDIO_I2S_AUTO_LISTEN 1` 后，每轮 TTS 播完、功放通道关闭，等待 350 ms 再自动进入下一轮监听。当前没有回声消除/唤醒词，建议先使用 `/talk` 或把扬声器音量调低避免自触发。

### 3.2 主 Web 聊天界面的虚拟麦克风/扬声器

**唯一 AI 设备是 ESP32：文字、语音、ASR、对话、TextTTS、Opus 解码全部在板端完成。电脑不调用豆包，只负责显示和采集。**

1. **原版界面保留**：`web/static/index.html` 的 HTML/CSS/按钮不变，仅在脚本末尾追加 `ESP32 virtual microphone/speaker` 事件绑定块。`web/server.py` 不加载 Cookie/session、不导入豆包客户端；它提供原版页面、`web/data` 历史展示缓存，以及把原版 API 翻译到 ESP32 WS 的兼容层。
2. 入口 `http://127.0.0.1:8765/`（localhost 允许浏览器 `getUserMedia`）。文字：原版 `POST /api/chat` → 后端 `proxy_chat` 连 ESP32 `/ws` 发 `{"type":"text","text":...,"conversation_id":...}`；ESP32 调豆包并回 `assistant`（真实 conversation_id）+板端 TTS PCM，后端只把完整回答转成原版 SSE `meta/delta/done` 并把显示问答追加到 `web/data`。原版历史 API `/api/conversations`、`/api/messages/<cid>` 只读本机显示缓存。
3. 朗读按钮：原版 `POST /api/tts` → `proxy_tts` 发 ESP32 `{"type":"speak","text":...}`；ESP32 把整段文字按句切分，复用有界流式 TTS（不并发第二路 TLS），PC 用 `speaking.sample_rate`（当前12 kHz）把 PCM 封装 WAV。长回答历史由浏览器累积 `delta` 后写入显示缓存，最终 `assistant` 只带 conversation_id。
4. **麦克风**：原版空输入框按钮 `#actionBtn` 触发 `startVoice`，按需连 `ws://172.16.3.83:8080/ws`（可加 `?esp=`），发 `{"type":"start","conversation_id":...}`；ESP32 回 `state:listening` 后浏览器官网 `getUserMedia` 打开麦克风，按 480 样本/960 B/30 ms 发 16 kHz S16LE PCM；再点停止刷新尾块并发送 `{"type":"stop"}`。ESP32 完成 ASR → 对话 → TextTTS → libopus 解码，以 JSON `partial/transcript/assistant/thinking/speaking/state` 和 24 kHz PCM 回传，浏览器用 Web Audio 播放。每轮空闲即关闭语音 WS，避免与文字转发争用设备通知 fd。
5. 语音等待中断线/35 秒无事件 watchdog/手动点停止都会复位并可重连；ESP32 侧断线时 TTS 检测 `s_ws_fd<0` 立即中止，TTS 总超时 45 秒。`{"type":"new"}` 清空设备会话。历史旧数据保留在 `F:\DeepSeek\doubao-web\data`，仓库显示缓存 `web/data` 合并恢复原对话。

### 3.3 串口文字

原有行为保留：直接输入中文回车走文字对话并流式打印；`/new` 清空会话 ID，`/id` 显示会话 ID。文字与语音轮次通过同一把 FreeRTOS 互斥锁串行使用聊天 SSE 缓冲区和 `conversation_id`。

## 4. voicegenie 协议实现要点

工程文件：

- `main/voicegenie_wire.c/.h`：纯 C protobuf 线格式编解码，无 ESP-IDF 依赖，可主机测试。
- `main/voicegenie.c/.h`：TLS + `esp_transport_ws` 客户端、Upgrade 请求、心跳、任务/会话状态机、帧重组/截断保护。
- `main/voice_engine.c/.h`：I2S 采集/播放、能量 VAD、Web `/ws` 服务、会话 JSON 构造、流式 ASR 处理、TextTTS 播放回调。
- `main/ogg_opus_decoder.c/.h`：纯 C 流式 Ogg 页/包解析 + libopus 解码。
- `main/app_main.c`：原有 WiFi/SNTP/NVS/串口/文字对话；聊天临时缓冲区改为仅在文字轮次堆分配，腾出约 24 KiB 给 TLS。

`WebSocketRequest` 关键字段：`2 appkey="GOqQpfo1fO7slHv8"`、`3 namespace="VoiceGenie"`、`5 event`、`6 payload(JSON字符串)`、`7 data(PCM/Ogg二进制)`、`8 task_id`、`9 seq_id`。`WebSocketResponse`：`1 task_id`、`4 event`、`5 status_code`、`6 status_text`、`7 payload`、`8 data`、`9 seq_id`。成功状态码为 `20000000`。

ASR 使用 `request_type=3` 会话：`StartTask` → 等 `TaskStarted`（取 field 1 `task_id`）→ `StartSession` → 等 `SessionStarted`。音频本体是 16 kHz 单声道 S16LE；固件把采集重排为 20 ms/640 B 帧后，**每 16 帧合并为一个 10,240 B 的 `TaskRequest`**（protobuf field 7，`seq_id` 从 1 递增）。原因是 ESP32-C3 上每 20 ms 发一个小 TLS 记录只能维持约 12–26 KiB/s，低于 32 KiB/s 的实时音频码率；实测 live voicegenie 接受 2560/5120/6400/7680/10240 B 的批量，且对同一 PCM 都返回同一句最终文本，因此由 640 B/20 ms 变为批量上传。`EndASR` 后服务端先返回中间/最终 `ASRResponse`，最后 `ASREnded`。`results[0].text` 为文本，`is_interim=true` 是中间结果，`is_interim=false` 是最终结果。固件实时解析中间结果发给浏览器，但只在最终结果非空时进入对话。

TextTTS 使用独立 WebSocket 会话 `request_type=5`，`tts.audio_config={bit_rate:32000, format:"ogg_opus", sample_rate:24000}`；`BidirectionalTTS` payload 为 `{"text":"<JSON转义后的回答>"}`，紧接着 `EndTTS`。`TTSResponse` field 8 是连续 Ogg 字节流，不是独立音频文件；固件把每个 field 8 原样喂给流式解码器，直到 `TTSEnded`。**短句可能把整段音频放在单个 `TTSResponse` 中**：实测“你好，测试收到。”单帧 Ogg 为 8,390 B，因此接收缓冲区从 4 KiB 按需 `realloc` 到帧长度（上限 32 KiB），不再假设每帧只要几 KiB；Ogg 解码器也只缓存当前单页（通常约 100 B），不会把整帧/整句复制到另一块大缓冲。

心跳：空闲等待时每 6 s 发送应用层 `Ping`（protobuf event，payload `{}`），服务端回 `Pong`，上层忽略该事件继续等待；WebSocket 层 Ping/Pong 与 Close 由 `esp_transport_ws` 自动处理。WSS Upgrade 请求含完整 `Cookie`/`User-Agent`/`Origin`，所以 `sdkconfig.defaults` 设 `CONFIG_WS_BUFFER_SIZE=8192`。

## 5. 内存与构建

- 目标：ESP32-C3，4 MB Flash，无 PSRAM，ESP-IDF v5.3.5。
- 原 `CONFIG_PARTITION_TABLE_SINGLE_APP` 的 1 MiB app 分区只余约 70 KiB，加入 voicegenie/TLS/opus 必然溢出。已新增 `partitions.csv`（NVS 24 KiB + phy 4 KiB + factory app **3 MiB**），`sdkconfig.defaults` 切到自定义分区表。
- 从旧版工作区升级：删除本地生成的 `sdkconfig`（和可选 `build/`）后 `idf.py build`，否则旧 sdkconfig 不会自动采用新分区表和 8 KiB WS 缓冲。
- 最终 Web 默认配置（`AUDIO_I2S_ENABLED 0`，使用本机真实凭据的本地未跟踪配置）ESP-IDF size 报告：DRAM 已用 124,550 B / 链接期剩余 196,746 B；Flash `.text` 857,032 B + `.rodata` 168,544 B；固件 0x111b00 B（约 1.07 MiB），3 MiB factory app 剩余 64%。
- 真实板端运行时（串口 `I(...) voice:` 日志）：开轮时 free heap 约 128–134 KB；ASR WSS 连接建立后约 73–79 KB；TTS 解码进行中最低约 37–55 KB（取决于单帧动态 RX 缓冲是否扩到 8+ KiB），仍可完成 Ogg 解码和 WebSocket 回传；整轮释放后回到约 117–130 KB，连续多轮没有逐轮下降趋势。这些数值是当前短/中句实测，不代表 25 s 最长语音或所有网络抖动的最坏值。
- 自带 `libogg` 的 `ogg_stream_init` 会一次分配约 28 KiB 状态；固件改用轻量流式 Ogg 解析（页头/lacing/续页/续包均处理），只保留当前单页（豆包通常约 100 B）和当前包缓冲区，且单个 `TTSResponse` 即使含 8+ KiB、数十页，也只逐页喂入。libopus 1.3.1 使用仓库组件的 `FIXED_POINT` 构建，解码器状态约 17.8 KB；24 kHz 解码 scratch 约 5.8 KB。
- Web endpoint `/ws` 接收缓冲为 32 KiB（可吸收约 1 s 的虚拟麦克风数据，用于容忍 WiFi/调度抖动）；`s_ws_rx` 2 KiB 容纳页面 960 B/30 ms 帧及 JSON 控制消息。WSS `TaskRequest` 使用 12 KiB 发送缓冲容纳 10,240 B 批量。
- lwIP 默认 TCP 收发窗口只有 5760 B。浏览器向 C3 流式发送 960 B 帧时实测入站吞吐只有约 12–18 KiB/s（延迟 ACK/小窗口，8 KiB 环形缓冲会被灌满并丢失尾音）；`sdkconfig.defaults` 将 `CONFIG_LWIP_TCP_WND_DEFAULT` 与 `CONFIG_LWIP_TCP_SND_BUF_DEFAULT` 调到 32768 后，最终浏览器实测 `dropped=0`、完整入站约 140 KB PCM。该配置同时增大 WSS 上行发送窗口。此项必须删除旧 `sdkconfig` 再构建。

干净构建命令（本机在 WSL Ubuntu 中验证）：

```powershell
wsl.exe -- bash -lc 'cd /mnt/f/DeepSeek/embedded-ai-agent/cli/direct/esp32_idf && source ~/esp/esp-idf/export.sh && rm -f sdkconfig && idf.py fullclean && idf.py build'
```

预期末尾（Web 默认配置）：`doubao_c3_direct.bin binary size 0x111b00 bytes`（约 1.07 MiB），factory app 分区 3 MiB，剩余约 64%。若打开 `AUDIO_I2S_ENABLED 1`，I2S 驱动会使 `.text` 增加，实测构建仍通过且分区余量充足。

## 6. 验证范围与主机测试

已做且可复现：

1. **固件编译**：ESP-IDF v5.3.5、`IDF_TARGET=esp32c3`，I2S 开启与关闭两种配置均编译通过。
2. **线格式**：`host_tests/test_voicegenie_wire.c` 验证 `StartTask`、带 task_id 的 `EndASR`、单帧 640 B `TaskRequest` 与浏览器抓包帧的字段/长度；并验证 `TaskStarted`、`ASREnded` 响应解码、截断保护和非法 key 拒绝。全部通过。固件上传时把 16 个这样的 20 ms 帧合并为 field 7 的 10,240 B 数据，live 探针验证 2560–10240 B 批量均被服务端接受并返回同一最终转写。
3. **Ogg/Opus 解码**：`host_tests/test_ogg_opus_decode.c` 自行编码 10 帧 Ogg Opus 并按 37 字节不对齐分片喂入，12 个 Ogg page、10 个 Opus 包解出 4644 个 24 kHz 样本（含 `pre_skip` 312@48k→156@24k 处理），自检 `PASS`；真实探针 Ogg（135 页/133 包/63,684 样本）也用同一解码器验证通过（含仓库固定点 libopus 构建）。
4. **实时协议探针（PC Python，账号凭据只在本机研究目录，不随仓库分发）**：
   - 从已登录浏览器抓包得到完整 ASR/TTS 帧、TaskRequest 640 B/20 ms、ASRResponse、TTSResponse；本工程 C 代码生成的 ASR/TextTTS StartSession JSON 原样回放给 live voicegenie：ASR 返回 `你好，这是一次语音合成测试。`（中间结果逐步更新、最终 `is_interim=false`），TextTTS 返回 13,740 B Ogg Opus（`OggS` 开头、`TTSEnded` 结束）。
   - 真实设备 TextTTS 还观察到**短句整段音频放在单个 `TTSResponse`**（如“你好，测试收到。”单帧 8,390 B Ogg）；最终动态 RX 缓冲修复后，C3 正常解出并在 `/ws` 回传 PCM。
   - 该账号为非官方网页协议的个人登录态，Cookie 不进入代码/仓库；过期后需重新导出。
5. **真实 ESP32-C3 板端回归（COM4，ESP32-C3 rev0.4，Embedded Flash 4MB/XMC，USB-Serial/JTAG）**：
   - 先用 esptool 读回并备份原 4 MiB flash，再烧录新 bootloader + 3 MiB 分区表 + app；串口确认分区表生效、WiFi 获得 `172.16.3.83`、`voice engine ready, WebSocket /ws on :8080, I2S=disabled`。
   - 用 PC Python WebSocket 客户端模拟虚拟麦克风：发送 `start` → 等 `listening` → 以 30 ms 间隔流式发 16 kHz PCM（约 4 s/126,182 B），收到中间/最终转写“你好，这是一次语音合成测试。”，随后收到豆包回答和 **24 kHz PCM 二进制帧**（如 67,848–160,008 B，1.4–3.3 s；峰值约 28k–32k、RMS 约 3.9k–5.5k，全部为有内容的 PCM，不是回环或空数据）。最终采用 10,240 B `TaskRequest` + 32 KiB 输入缓冲后，连续 4 s 与 8 s（两遍语音）两轮均为 `dropped=0`，转写分别为完整单句与重复两遍；第二轮结束后无错误。
   - 用 Edge/Chromium 打开本仓库经 `web/server.py --port 8766` 提供的调试页，`--use-file-for-fake-audio-capture` 播放本地 SAPI 合成语音 WAV 作为虚拟麦克风：页面真实调用 `getUserMedia`/`ScriptProcessor`，走 `start`→`listening`→`stop` 流程。**最终版（lwIP 32 KiB TCP 窗口）实测**：`framesSent=146`、设备 `web capture finished: frames=174 chunks=11 dropped=0 bytes`，ASR 最终文本精确为“好，这是一次语音合成测试。”，豆包回答“收到，测试正常。”，浏览器收到 **97 个 24 kHz PCM 帧**（`framesRecv=97`，`playUntil` 随播放推进），`PAGE_ERRORS=[]`、串口 `drop_warns=0/error_lines=0/reboot=0`；TTS 结束时设备 free heap 54,596 B，整轮结束 130,308 B。早先小 TCP 窗口下同一页面曾出现 `buffer full` 丢帧和转写不完整，调大 lwIP 窗口后消失；页面曾试过 5760 B/180 ms 大块，实测浏览器→C3 反而更慢，已回退为 960 B/30 ms + 停止刷尾块。
   - 真实测试中还遇到两次外部 voicegenie 瞬时失败（一次 TTS WSS Upgrade 超时，一次 `transport_ws` 写超时后返回错误并回到 `idle`）；固件没有 hard fault/重启，能回收并继续后续轮次。`voicegenie` 连接已加一次 600 ms 重试，但上游服务限流/抖动时仍可能向浏览器返回 `error`，稍后重试即可。

**未做/未验证**：当前板子没有连接 INMP441/MAX98357A，因此 I2S 引脚电平/采样时序、真实声学门限、DMA 连续播放听感、`AUDIO_I2S_AUTO_LISTEN` 仍需接线后上板实测；Web 虚拟音频通路的真实板端验证见上。`/talk` 是半双工按轮次，开启 `AUDIO_I2S_AUTO_LISTEN` 在没有回声消除时可能被自身扬声器触发。25 s 最长语音、WiFi 拥塞或上游长时间限流下的最坏堆/丢帧不在上述回归覆盖内；若需更多余量可把 `VOICE_TTS_TEXT_MAX` 从 800 降到 500，或关闭 `AUDIO_I2S_AUTO_LISTEN` 并减少同时连接的 Web 客户端。

主机测试命令示例（WSL）：

```bash
bash /mnt/f/DeepSeek/embedded-ai-agent/cli/direct/esp32_idf/host_tests/run_host_tests.sh
# 可选：用实时探针夹具验证真实 TextTTS 字节流
/tmp/doubao_voice_host_tests/test_ogg_opus_decode text_tts_probe.ogg /tmp/decoded.pcm
```

（`run_host_tests.sh` 不需要任何外部夹具：wire 测试使用固定抓包向量，Ogg 测试自行编码 10 帧合成音频并做 37 字节不对齐分片解码，应输出 `PASS`。`text_tts_probe.ogg` 是本地实时探针生成的临时夹具，不入库。主机链接系统 libopus 为浮点版，与固件固定点版输出数值可有小的舍入差异，样本数与协议一致。）

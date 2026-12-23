# 设备端架构与扩展

## 边界

```text
             设备外                  │                 设备内
Web ─────┐                          │
         ├─── 应用消息 / PCM ────────┼── frontends/web.c ───────┐
CLI ─────┘                          │  frontends/console.c ────┼── platform/runtime.c
                                    │  frontends/i2s.c ────────┘          │
                                    │                                 core/agent.c
                                    │                      ┌─────────────┼─────────────┐
                                    │                 agent_chat_t   agent_speech_t  agent_spool_t
                                    │                      │             │             │
                                    │                HTTP 流式对话     语音服务       设备暂存
```

[固件入口](../firmware/main/app_main.c) 将编译选中的对话、语音与临时存储接口组装成一个 `agent_t`。所有端共用一个设备工作线程，只有当前轮的交互端能接收这轮的文本、状态和 PCM。WebSocket 路由和板载驱动可以同时编译，也可以各自关闭。

| 位置 | 职责 |
| --- | --- |
| [core/agent.h](../firmware/core/agent.h) 和 [agent.c](../firmware/core/agent.c) | 标准 C 接口、输入检查、识别 → 对话 → 可选朗读的顺序、事件分发。没有供应商、芯片、RTOS 或 HTTP 依赖 |
| [core/sentences.c](../firmware/core/sentences.c) | 增量 UTF-8 分句，限制每句长度，清理语音文本中的部分 Markdown 标记 |
| [main/platform](../firmware/main/platform/) | Wi-Fi、时间同步、NVS、Flash 暂存、单工作线程。独占执行以控制内存上限 |
| [main/boards](../firmware/main/boards/) | `IDF_TARGET` 选择的 I2S 引脚。允许本地配置覆盖 |
| [main/providers/doubao](../firmware/main/providers/doubao/) | 文字请求与流式响应、VoiceGenie 识别与合成、Ogg/Opus 解码 |
| [main/providers/compatible](../firmware/main/providers/compatible/) | 千问与 DeepSeek 共用的 Chat Completions 请求、分片 SSE、会话上下文，以及 ESP-IDF HTTPS 传输 |
| [main/frontends](../firmware/main/frontends/) | 串口、WebSocket 及 I2S 的输入和输出。可按交互端能力只实现部分回调 |
| [web](../web/) 和 [cli](../cli/) | 连接设备的两个客户端。Web 本机服务提供 HTML、地址和本地历史，浏览器直接打开设备的 WebSocket |

## 请求生命周期

1. 交互端提交 `agent_request_t` 和 `agent_frontend_t`。运行时验证输入和可用能力，复制请求，然后唤醒工作线程。忙时直接拒绝，其他连接无法更改当前轮的会话或停止采集。
2. 语音轮次先建立识别连接。服务准备好后核心才发 `AGENT_LISTENING`，交互端通过 `capture` 回调将 PCM 交给识别器。最后一批 PCM 发送完毕或服务端提前结束识别后，释放语音连接。
3. 对话服务收到文字和可选的图片 URL，逐个回调 `delta`。核心立即将增量交给交互端。需要语音回复时，同时把文字写入临时分区。纯文字请求不使用该分区。
4. 对话成功才发送 `AGENT_ASSISTANT` 和会话 ID。随后按需从缓存分句合成，解码后的 PCM 交给 `play`。独立朗读 `AGENT_SPEAK` 直接进入分句和合成流程，不发起对话，也不写入历史。
5. 工作线程记录已确认的会话 ID，释放本轮并通知 `AGENT_IDLE`。若合成失败，已确认的文字仍然有效。WebSocket 断开后会停止向该连接输出，进行中的网络调用可能需要等到下一次回调或超时才能退出。

豆包沿用旧版 NVS 命名空间和 `conv_id` 键。兼容接口仅在设备 RAM 保留一个活动 ID 和最近两轮文字，每轮最多保留用户问题前 768 字节与回复前 1536 字节，保留完整的 UTF-8 字符。图片只附在当前请求里。Web 缓存用于显示，不能恢复设备重启前的 RAM 上下文。

## 设备协议

Web 和 CLI 使用同一个 `ws://<设备IPv4>:8080/ws`。客户端先发送 `{"type":"capabilities"}`。固件回复的 `device`、`provider`、`speech_provider` 来自本次编译和配置，布尔字段 `text`、`image`、`voice`、`tts` 指示可用功能。能力查询检查本地参数，不验证云端账号、接线或芯片身份。

| 请求 | 输入和响应 |
| --- | --- |
| `text` | `text` 必填，可附 `image_url`、`conversation_id` 和 `tts`。依次收到 `thinking`、`delta`、`assistant`、可选的 `speaking` 与 PCM、`idle` |
| `start` | 可附 `conversation_id`、`tts`。等 `listening` 后发送 PCM 二进制帧。设备可以回传 `partial`，确认 `transcript` 后走文字对话流程 |
| `stop` | 只结束当前连接的录音，读取完已排队音频后继续识别。中途放弃整轮可关闭连接 |
| `speak` | 必填 `text`。只合成朗读，先发 `speaking` 和 `sample_rate`，再发 PCM，最后 `idle` |
| `new` | 空闲时清空当前会话 ID，下次提问创建新会话 |

状态帧格式为 `{"type":"state","state":"thinking"}`。文字增量在 `delta.text`，完整回答由接收端按序拼接。会话 ID 在 `assistant.conversation_id`。错误在 `error.message`，收到 `idle` 后再开始下一轮。不要在同一连接并发提交多个请求。

`conversation_id` 省略时沿用设备当前会话，空串表示新会话，最多 63 个 ASCII 字母、数字、下划线或连字符。省略 `tts` 时随设备的语音合成能力决定。单条文字最长 1800 个 UTF-8 字节，单条 HTTPS 图片链接最长 768 字节。上行 WebSocket 帧上限 4096 字节，不支持分片消息。音频格式见 [语音说明](VOICE.md)。

## 新增适配器

- **开发板** 在 `firmware/main/boards/` 添加与 IDF 目标同名的头文件。相同芯片的不同接线可使用 `AGENT_CONFIG_DIR`。若需要其他编解码器或总线，为其单独实现硬件交互端。迁移到非 ESP-IDF 系统还需要替换任务、存储、网络传输和驱动，核心可继续使用。
- **对话服务** 在 `main/providers/` 下实现 `agent_chat_t`，提供名称、图片能力、可选配置检查、会话策略和 `chat` 函数。在 [main/CMakeLists.txt](../firmware/main/CMakeLists.txt) 注册源文件和对应的 `chat_symbol`。服务端返回的文本只经 `emit` 交付，回调拒绝时应停止发送并清理资源。
- **语音服务** 实现 `agent_speech_t`。识别器通过 `capture` 取得音频，合成器将已解码音频送给 `play`。私有协议、鉴权、音频封包与重采样留在适配器内。将源文件与 `AGENT_SPEECH_IMPL` 加入构建选择。
- **屏幕或其他交互端** 实现 `agent_frontend_t`，从 `event` 更新显示，按需实现采音和播放。使用 `runtime_submit` 提交请求，保持 `ctx` 有效直到收到 `AGENT_IDLE`。阻塞式外设操作应避免拖慢增量接收。

当前协议没有 GPIO 操作、定时任务或任意命令执行接口。未来增加设备控制时，应由固件校验允许的操作及参数，并返回实际执行结果。

## 真机验收

1. 观察串口的目标芯片、对话服务、语音服务和 Wi-Fi 地址，用 CLI 的 `info` 核对能力。断开设备后，确认旧记录仅能查看，新聊天和朗读均无法完成。
2. 启用 Web，分别测试文字与语音。浏览器的网络面板只应出现本机历史接口和设备的 `/ws`。阻止电脑访问外网、保留局域网以及开发板外网时，应仍能正常对话。
3. 在一个连接录音时，从另一个连接发文字请求，应收到忙的错误，原连接继续接收音频。断开录音连接，等待清理完成后再发新请求。
4. 选择千问并发送服务可访问的图片链接。检查输入控件依设备能力启用，电脑不请求图片。只开启文字时检查语音按钮不可用。
5. 用 `AGENT_WEB=OFF` 和 `AGENT_I2S=on` 独立构建，使用实物麦克风和功放测试 `/talk`、尾音与多句播放，再测试自动监听。

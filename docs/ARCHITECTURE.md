# 设备端架构与扩展

## 边界

```text
             设备外                  │                 设备内
Web ─────┐                          │
         ├─── 消息 / 音频 ──────────┼── frontends/web.c ───────┐
CLI ─────┘                          │  frontends/console.c ────┼── platform/runtime.c
                                    │  frontends/i2s.c ────────┘          │
                                    │                                 core/agent.c
                                    │                      ┌─────────────┼─────────────┐
                                    │                 agent_chat_t   agent_speech_t  agent_spool_t
                                    │                      │             │             │
                                    │                HTTP 流式对话     语音服务       设备暂存
```

[固件入口](../firmware/main/app_main.c) 将编译选中的对话、语音、临时存储和可选的合成任务执行器组装成一个 `agent_t`。所有交互端共用一个对话工作线程，同一轮的语音合成可在后台任务中运行。只有当前轮的交互端能接收这轮的文本、状态和音频。WebSocket 路由和板载驱动可以同时编译，也可以各自关闭。

| 位置 | 职责 |
| --- | --- |
| [core/agent.h](../firmware/core/agent.h) 和 [agent.c](../firmware/core/agent.c) | 标准 C 接口、输入检查、识别 → 对话 → 可选朗读的顺序、事件分发。没有供应商、芯片、RTOS 或 HTTP 依赖 |
| [core/sentences.c](../firmware/core/sentences.c) | TextTTS 的增量 Markdown 过滤与 UTF-8 分句 |
| [main/platform](../firmware/main/platform/) | Wi-Fi、时间同步、NVS、Flash 历史与朗读暂存、单轮调度，以及按可用内存决定是否启动并发合成任务的 `agent_executor_t` |
| [main/boards](../firmware/main/boards/) | `IDF_TARGET` 选择的 I2S 引脚。允许本地配置覆盖 |
| [main/providers/doubao](../firmware/main/providers/doubao/) | 文字请求与流式响应、VoiceGenie 识别与合成、Ogg/Opus 转发或解码 |
| [main/providers/compatible](../firmware/main/providers/compatible/) | 千问与 DeepSeek 共用的 Chat Completions 请求、分片 SSE、会话上下文，以及 ESP-IDF HTTPS 传输 |
| [main/frontends](../firmware/main/frontends/) | 串口、WebSocket 及 I2S 的输入和输出。可按交互端能力只实现部分回调 |
| [web](../web/) 和 [cli](../cli/) | 连接设备的两个客户端。Web 本机服务只提供界面资源和设备地址，浏览器直接通过设备的 WebSocket 交互并访问历史 |

## 请求生命周期

1. 交互端提交 `agent_request_t` 和 `agent_frontend_t`。运行时验证输入和可用能力，复制请求，然后唤醒工作线程。忙时直接拒绝，其他连接无法更改当前轮的会话或停止采集。
2. 语音轮次先建立识别连接。服务准备好后核心才发 `AGENT_LISTENING`，交互端通过 `capture` 回调将 PCM 交给识别器。最后一批 PCM 发送完毕或服务端提前结束识别后，释放语音连接。
3. 对话适配器提交文字和可选的图片 URL。核心将原始 `delta` 交给交互端，成功后用 `AGENT_ASSISTANT` 确认会话 ID 和可用的回答引用。
4. 启用自动朗读时，核心根据对话与语音适配器的能力选择下表中的一种方式。手动朗读 `AGENT_SPEAK` 使用请求中的引用或文字，不发起对话。两种方式都可通过 `play_ogg_opus` 交付原始压缩音频，或在设备解码后通过 `play` 交付 PCM。
5. 工作线程等待本轮语音任务结束，记录已确认的会话 ID，释放本轮并通知 `AGENT_IDLE`。若合成失败，已确认的文字仍然有效。WebSocket 断开后会停止向该连接输出，进行中的网络调用可能需要等到下一次回调或超时才能退出。

| 朗读方式 | 适配器约定 |
| --- | --- |
| 原生引用 | 对话适配器可用 `agent_chat_t.current_reply` 提供回答引用。语音适配器用可选的 `agent_speech_t.accepts_reply` 判断是否兼容，用 `read_reply` 朗读。可选的 `stream_reply` 能提前连接，随后获取核心发布的不可变引用。仅本轮使用的附加标识不写入 Flash。配对成功后，新回答只走引用路径，不写 `tts_spool`。引用缺失或朗读失败时不改发全文 |
| 文本合成 | 其他组合通过 `synthesize` 接收经过[过滤和分句](VOICE.md#哪些内容会读出来)的文字。自动朗读可在接收增量时启动后台合成，手动朗读直接处理请求中的文本 |

## 设备历史

固件为 Web、CLI、串口和板载 I2S 共用的问答保存历史。每条记录对应一轮已确认的提问与回答，包括语音识别得到的文字、回答原文、会话标识和可用的 `speech_ref`。图片链接字段只保留附图标记，不写入 URL。重读、连接和翻页都不产生新对话，也不保存音频。

[4 MiB 分区表](../firmware/partitions.csv) 保持 `factory` 起始地址和 `tts_spool` 不变。首次升级需同时写入分区表和应用，使用 [`idf.py flash`](../README.md#选择构建组合)，不要擦除整片 Flash。

| 分区 | 类型 | 偏移 | 大小 | 用途 |
| --- | --- | --- | --- | --- |
| `factory` | app / factory | `0x10000` | 2 MiB | 应用固件 |
| `chat_history` | data / `0x41` | `0x210000` | 1 MiB | 未加密的环形问答记录 |
| `tts_spool` | data / `0x40` | `0x310000` | 960 KiB | 文本自动朗读暂存 |

每轮提问和回答正文合计上限为 128 KiB（UTF-8）。空间不足时按写入顺序淘汰最早的完整轮次。页面读取设备上的记录，Python 服务不保存历史，浏览器仅保留当前标签页内的视图。旧电脑文件和浏览器数据不会自动迁入设备。

**模型上下文单独管理。** 豆包沿用旧版 NVS 命名空间和 `conv_id` 键。兼容接口仅在设备 RAM 保留一个活动 ID 和最近两轮文字，每轮最多保留用户问题前 768 字节与回复前 1536 字节，保留完整的 UTF-8 字符。打开历史不会向服务端重新发送旧消息，也不能恢复设备重启前的 RAM 上下文。

## 设备协议

固件只提供 `ws://<设备 IPv4>:8080/ws`。电脑的 Python 服务在 `127.0.0.1` 提供界面，浏览器通过局域网直接收发设备消息。网页和 CLI 共用唯一的交互连接，新连接接入后上一条连接退出。连接为明文且无客户端身份验证，任何能连接的客户端都能读取或删除设备历史。请仅在可信局域网使用。

客户端先发送 `{"type":"capabilities"}`。固件回复的 `device`、`provider`、`speech_provider` 来自本次编译和配置，布尔字段 `text`、`image`、`voice`、`tts` 指示可用功能。`speech_by_id` 表示支持原生引用朗读，`speech_filter` 表示文本合成支持跨段过滤 Markdown，`interrupt` 表示支持打断。能力查询检查本地参数，不验证云端账号、接线或芯片身份。

**音频协商**　浏览器支持实时 Opus 解码时发送 `{"type":"capabilities","audio_format":"ogg_opus"}`。设备接受后在能力回复和 `speaking` 状态中均返回 `audio_format:"ogg_opus"`，后者还会带上豆包的源配置 `sample_rate:24000`。二进制帧按顺序组成 Ogg 字节流，帧边界可以落在 Ogg 页或 Opus 包中间。未协商时设备发送单声道 PCM16，采样率由 `speaking.sample_rate` 指定。协商仅对当前连接生效，麦克风上行保持 16 kHz 单声道 PCM16。

| 请求 | 输入和响应 |
| --- | --- |
| `text` | `text` 必填，可附 `image_url`、`conversation_id` 和 `tts`。收到 `thinking` 后开始接收 `delta`，成功时由 `assistant` 确认。启用合成时，`speaking` 和音频可先于 `assistant` 到达 |
| `start` | 可附 `conversation_id`、`tts`。等 `listening` 后发送 PCM 二进制帧。设备可以回传 `partial`，确认 `transcript` 后走文字对话流程 |
| `stop` | 只结束当前连接的录音，读取完已排队音频后继续识别。中途放弃整轮可关闭连接 |
| `interrupt` | 仅当前轮所属的连接可打断朗读。设备停止合成和输出，保留文字流与会话更新。其余连接发来的打断命令会被忽略 |
| `speak` | 手动朗读携带 `speech_ref` 或 `text`，二选一。设备用 `speaking` 声明音频格式，输出音频后发送 `idle` |
| `new` | 空闲时清空当前会话 ID，下次提问创建新会话 |
| `history` | 用 `request_id` 关联历史请求和响应。`op` 取 `list`、`read` 或 `remove`。`before` 指定更早记录的序号游标 |

状态帧格式为 `{"type":"state","state":"thinking"}`。文字增量在 `delta.text`，完整回答由接收端按序拼接。会话 ID 在 `assistant.conversation_id`。错误在 `error.message`。音频和文字可能交错到达，客户端需分别维护采样率、已接收文本和会话 ID。

**按 ID 重读**　设备声明 `speech_by_id:true` 时，客户端可把 `assistant.speech_ref` 原样交回设备。引用中的 `conversation_id`、`message_id` 和可选的 `question_id` 均为字符串，保存历史时勿转为数字。该请求不携带 `text`，也无需分段。

```json
{"type":"speak","speech_ref":{"conversation_id":"123","message_id":"456","question_id":"789"}}
```

**按文本重读**　其他模型或没有引用的旧历史可使用 `speak` 的 `text` 字段。长文本在同一连接上按顺序发送，每段等待 `idle`。`continuation` 表示承接上一段的过滤状态，`more` 表示后面还有内容。只有代码的中间段可能没有音频，客户端仍需继续提交下一段。

| `speak` 所在位置 | `continuation` | `more` |
| --- | --- | --- |
| 单段 | 省略 | 省略 |
| 长文本首段 | `false` | `true` |
| 中间段 | `true` | `true` |
| 最后一段 | `true` | `false` |

**`assistant` 确认回复，`idle` 结束本轮。** 固件保存已确认的问答。切换或新建对话、删除当前对话、加载更早的历史消息都会打断播放。切换后，旧轮的文字和会话 ID 不会覆盖当前对话。

**历史分页**　客户端用 `history` 的 `list` 查询对话，侧栏每页 16 个。连接时默认打开最近的对话。`read` 每页最多返回 5 轮问答，通常控制在约 16 KiB 内，单轮超过此预算时可独立成页。翻页使用序号游标 `before`，不依赖客户端时钟。网页最多保留 30 条已加载消息，向上滚动可加载更早的记录。`remove` 删除设备上的对话，对所有客户端生效。

音频帧没有轮次标识，`{"type":"interrupt"}` 也没有单独的确认帧。页面立即停止播放并忽略后续旧音频，收到旧轮的 `idle` 后才向当前选中的对话发送下一条请求。若只剩浏览器缓冲的音频，清空本地解码和播放队列即可。

`conversation_id` 省略时沿用设备当前会话，空串表示新会话，最多 63 个 ASCII 字母、数字、下划线或连字符。省略 `tts` 时随设备的语音合成能力决定。单条文字最长 1800 个 UTF-8 字节，单条 HTTPS 图片链接最长 768 字节。上行 WebSocket 帧上限 4096 字节，不支持分片消息。音频格式见 [语音说明](VOICE.md)。

## 新增适配器

- **开发板** 在 `firmware/main/boards/` 添加与 IDF 目标同名的头文件。相同芯片的不同接线可使用 `AGENT_CONFIG_DIR`。若需要其他编解码器或总线，为其单独实现硬件交互端。迁移到非 ESP-IDF 系统还需要替换任务、存储、网络传输和驱动，核心可继续使用。
- **对话服务** 在 `main/providers/` 下实现 `agent_chat_t`，提供名称、图片能力、可选配置检查、会话策略和 `chat` 函数。在 [main/CMakeLists.txt](../firmware/main/CMakeLists.txt) 注册源文件和对应的 `chat_symbol`。服务端返回的文本只经 `emit` 交付，回调拒绝时应停止发送并清理资源。
- **语音服务** 实现 `agent_speech_t`。识别器通过 `capture` 取得音频。文本合成器调用 `agent_synthesis_t.produce` 获取文字，写回调收到 `NULL` 时可继续接收已生成的音频。原生朗读按上表对接引用接口。合成和播放期间检查 `interrupted`。支持原样输出 Ogg/Opus 的适配器设置 `ogg_opus_hz`，在 `play_ogg_opus` 可用时向它交付压缩数据。其余情况解码后将 PCM 交给 `play`。将源文件与 `AGENT_SPEECH_IMPL` 加入构建选择。
- **屏幕或其他交互端** 实现 `agent_frontend_t`，从 `event` 更新显示，按需实现采音、播放和 `interrupted`。使用 `runtime_submit` 提交请求，保持 `ctx` 有效直到收到 `AGENT_IDLE`。启用并发合成时，对话和语音任务都可能调用交互端，共享的通信通道应按完整帧串行写入。

当前协议没有 GPIO 操作、定时任务或任意命令执行接口。未来增加设备控制时，应由固件校验允许的操作及参数，并返回实际执行结果。

## 真机验收

1. 观察串口的目标芯片、对话服务、语音服务和 Wi-Fi 地址，用 CLI 的 `info` 核对能力。断开设备后，检查当前页面仍能显示已加载的内容，读取更多历史、新聊天和朗读都无法完成。离线刷新后页面不应从电脑恢复聊天记录。
2. 在本机打开 Web 页面，分别测试文字与语音。浏览器的网络面板只应出现本机资源、设备地址配置和设备的 `/ws`。历史通过 `/ws` 读取。阻止电脑访问外网、保留局域网以及开发板外网时，应仍能正常对话。
3. 在一个页面播放时打开另一个页面，确认新连接接替旧连接，旧音频停止且不转到新页面。检查新页面重新协商音频格式。
4. 选择千问并发送服务可访问的图片链接。检查输入控件依设备能力启用，电脑不请求图片。只开启文字时检查语音按钮不可用。
5. 用 `AGENT_WEB=OFF` 和 `AGENT_I2S=on` 独立构建，使用实物麦克风和功放测试 `/talk`、尾音与多句播放，再测试自动监听。
6. 启用语音合成后，分别向 Web 发送文字和语音问题，确认回答自动播放。朗读期间分别点击扬声器、发送新消息、点麦克风。核对旧音频停止，前一轮可保留文字，下一轮在 `idle` 后发出，麦克风在 `listening` 后上传。用长回答检查多句衔接和末尾音频。
7. 豆包对话搭配豆包语音时，核对 `assistant.speech_ref` 和重开历史后的 `speak` 请求，确认引用朗读未发送全文。另用文本合成检查长代码块跨段跳过、正文继续朗读、复制和历史保留原文。
8. 选同一条已有回答按 ID 重读，对比协商 Opus 与省略 `audio_format` 的播放。核对 `speaking`、设备转发的字节数、缓冲耗尽次数及尾音，确保切换对话后旧解码结果不会继续播放。
9. 在同一测试对话中核对历史分页和按 ID 重读。重启设备后用另一浏览器连接，确认自动打开最近的对话、问答与朗读 ID 保留、接入和重读没有新增记录。

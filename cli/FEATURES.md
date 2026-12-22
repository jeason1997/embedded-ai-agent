# 豆包网页版功能提取报告

- 分析日期：2026-12-22（Asia/Shanghai）
- 入口：`https://www.doubao.com/chat/`
- 方法：抓取入口 HTML 与主 bundle → 无头 Edge 加载页面、记录网络请求 → 下载页面实际加载的懒加载 chunk → 正则/上下文静态提取 → 在页面上下文里发一次未登录请求验证协议。
- 结论先行：**豆包网页版是一个带浏览器签名的单页应用，核心对话接口是 `POST /chat/completion`（SSE 流式），签名（`a_bogus`/`msToken`）由页面自带的 webmssdk hook `window.fetch` 自动追加。** 因此 CLI 不需要自己实现签名算法，只要在已登录的页面上下文里 `fetch()` 即可复用整套网页协议。

## 1. 分析对象与指纹

| 文件 | 大小 | SHA-256 |
|---|---:|---|
| 入口 HTML | 610,111 B | `64d77f7ce76c0a3d76284b2bdb62edd6b17a404013e87578bc247f5062d7ab7f` |
| `chat.6eeed6cc3f.js`（主聊天 bundle） | 2,753,628 B | `e62332fc5ec5658f97c0d208da106d73f3cf2a1a5f25b4ce469d5e8b8fe09fb1` |
| `gny.8166f860ff.js` | 1,239,672 B | `a5977226d2afac5f5a4836ad15e8e6021e78d76699ced408c8aae671ddc2b353` |
| `lib-polyfill.d927f22af5.js` | 160,813 B | `b026de525386621e68ef5c478f88ab629e66e88ed10d7355681e25176be29672` |

动态加载观测（无头 Edge，未登录）：

- 一次页面加载共记录 **518** 个请求，其中脚本请求 368 个（去重后 **362** 个 JS 文件，合计 **32,807,738 B**，全部下载用于静态分析，0 个下载失败）。
- 页面版本标识：`pc_version=3.50.7`、`version_code=20800`、`aid=497858`、`samantha_web=1`、`use-olympus-account=1`。
- 页面 SSR 数据与接口请求里的默认 bot：`7338286299411103781`（名称“豆包”）。
- 从主 bundle 的字符串常量中静态提取到 **943** 个候选 API/路由路径（含前端路由，如 `/chat/new`；主 bundle 占 807 个）。完整清单见 `research/web_endpoints.txt`，统计见 `research/analysis_stats.json`。**候选 ≠ 全部在线可用**。

## 2. 已实测的协议事实

1. 无头 Edge 打开 `/chat/` 后，`window.fetch.toString()` 不再是 `native code`，说明页面签名 hook 已生效。
2. 在页面上下文执行 `fetch('/chat/completion?...', {method:'POST', body: JSON.stringify(payload), credentials:'include'})`，浏览器自动把请求发成：
   `POST https://www.doubao.com/chat/completion?...&a_bogus=<...>`，HTTP 状态 **200**，`content-type: text/event-stream`。
3. 未登录/自动化环境下，SSE 返回示例（两次探针）：
   - `event: SSE_HEARTBEAT` → `data: {}`
   - `event: STREAM_ERROR` → `{"error_code":710022004,"error_msg":"rate limited","extra":{"decision":"{\"type\":\"verify\",...}"}}`（风控人机验证）
   - 或 `error_code:710022002` `当前服务访问频繁，请稍后重试`（频率限制）
   - `event: SSE_REPLY_END` → `{"end_type":3}`
4. 由此确认：请求路径、请求体结构、签名注入、SSE 帧格式都能走通；**登录后的正常回答流未在本环境验证（没有可用的登录账号）**。

## 3. 从 bundle 还原出的对话协议

### 3.1 请求

`POST https://www.doubao.com/chat/completion?<公共参数>`，`Content-Type: application/json`，另有 `agw-js-conv: str` 等头。请求体核心字段：

```jsonc
{
  "client_meta": {
    "local_conversation_id": "local_<新会话随机数>",   // 新会话
    "conversation_id": "<旧会话ID或空>",              // 续聊
    "bot_id": "7338286299411103781",
    "last_section_id": "",
    "last_message_index": null
  },
  "messages": [{
    "local_message_id": "<uuid>",
    "content_block": [{
      "block_type": 10000,                           // 文本块
      "content": {
        "text_block": {"text": "<用户输入>", "icon_url": "", "icon_url_dark": "", "summary": ""},
        "pc_event_block": ""
      },
      "block_id": "<uuid>", "parent_id": "", "meta_info": [], "append_fields": []
    }],
    "message_status": 0
  }],
  "option": {
    "create_time_ms": 0, "need_create_conversation": true,
    "need_deep_think": 0,                            // 深度思考开关
    "answer_with_suggest": false, "tts_switch": false,
    "sse_recv_event_options": {"support_chunk_delta": true},
    "recovery_option": {"is_recovery": false, "req_create_time_sec": 0, "append_sse_event_scene": 0},
    "message_storage_type": 0
    // ...其余为 UI/实验开关，见 doubao_cli.py: build_payload
  },
  "ext": {
    "use_deep_think": "0", "fp": "<s_v_web_id>", "collection_id": "",
    "commerce_credit_config_enable": "0", "sub_conv_firstmet_type": "1"
  }
}
```

### 3.2 响应（SSE）

主 bundle 的 `StreamEventType` 枚举列出的事件名：

`SSE_ACK`、`STREAM_MSG_NOTIFY`、`STREAM_CHUNK`、`FULL_MSG_NOTIFY`、`SSE_REPLY_END`、`STREAM_ERROR`、`STREAM_TIMEOUT_CONTROL`、`FETCH_STREAM`、`CHUNK_DELTA`、`GENERAL_TASK_ACTION_EVENT`、`ASYNC_CHUNK_SNAPSHOT`、`SSE_LOADING_STATE`、`SSE_HEARTBEAT`、`DOWNSTREAM_VERBOSE`、`DOWNLINK_CMD`、`PUSHEVENT_CMD`、`VUI_CMD`。

CLI 解析器处理：

- `SSE_ACK`：读取 `ack_client_meta.conversation_id`，保存为后续续聊的会话 ID。
- `STREAM_CHUNK`：`patch_op[].patch_value.content_block[]`，按 `block_type` 区分：`10000` 文本（`content.text_block.text`）、`10040` 思考（`content.thinking_block`）、代码块 `content.code_block`；`patch_object==102` 时解析 `patch_value.content` 里的 JSON `text`。
- `CHUNK_DELTA`：增量文本（`{"text":"..."}`）；根据最近一次 patch 的 `block_type` 决定追加到回答还是思考过程。
- `FULL_MSG_NOTIFY` / `ASYNC_CHUNK_SNAPSHOT`：只作为兜底快照，不直接追加，避免与增量重复。
- `STREAM_ERROR`：提取 `error_code/error_msg/extra` 并给出可操作提示（`710022004`=人机验证，`710022002`=频率限制）。
- `SSE_REPLY_END`：记录 `end_type`。

### 3.3 签名机制

- 主 bundle 引用了 `rc-client-security/c-webmssdk/1.0.0.43/webmssdk.es5.js`，其安全路径包含：`/alice`、`/samantha`、`/passport`、`/biz`、`/chat/completion`、`/chat/async/chunk_stream`、`/creativity/canvas_workspace/tool/exec`。
- 实测网络请求里，`/alice/basic/launch`、`/alice/im/launch`、`/alice/user/config/pull`、`/chat/completion` 等均带 `a_bogus=...`；`a_bogus`、`msToken`、`web_id`、`tea_uuid`、`web_tab_id` 被请求缓存层列为不许缓存的动态参数。
- 页面初始化的 fetch hook 会自动补 `a_bogus`/`msToken`；CLI 直接调用页面上下文 `fetch`，所以不用逆向签名算法本身，也更能跟上其更新。

## 4. 功能地图与 CLI 覆盖

| 功能域 | 网页版证据（接口 / 字段 / UI） | CLI 当前支持 |
|---|---|---|
| 流式文本对话 | `/chat/completion`、SSE `STREAM_CHUNK`/`CHUNK_DELTA` | ✅ `chat` 单轮/交互式，实时流式输出 |
| 多轮上下文 | `conversation_id`（`SSE_ACK.ack_client_meta`） | ✅ 本地保存会话名→ID，后续轮次只发新消息；`--new`/`--conversation` |
| 深度思考 | `option.need_deep_think`、`ext.use_deep_think`；`use_auto_cot`、`need_deep_think` 在 bundle 中可见 | ✅ `--deep-think`；思考过程 `--show-think`（按 `thinking_block`/`CHUNK_DELTA` 路由，best-effort） |
| 模型/模式选择 | UI `data-testid="chat_input_action_model"`（“快速”）、`default_reply_mode_web_value`、action bar 配置 | ⚠️ 仅默认模型；`--bot-id` 可换 bot，未实现模式下拉 |
| 会话列表/历史/重命名/置顶/归档/删除 | `/samantha/im/conversation/list`、`basic_info`、`pin`、`unpin`、`batch_delete`、`count`；`/alice/conversation/list`、`archive`、`clear`、`pin`、`unpin`、`update`、`create_section`、`create_sub_conversation`、`info` | ⚠️ 未实现“列出网页历史会话”；需 `--conversation ID` 手动续聊已有对话 |
| 消息列表/导出 | `/alice/message/list`、`list/v2`、`export/get`、`export/save`、`/alice/message/content` | ❌ |
| 停止生成/重新生成/重新编辑 | `/im/message/break_stream_msg`、`/im/message/switch_regenerate`、`/im/message/update_content`、`option.is_regen`、`resend_for_regen` | ❌（Ctrl+C 只停止本地等待） |
| 消息反馈/举报 | `/im/message/feedback_msg`、`/alice/message/report`、`/samantha/feedback/tool_message` | ❌ |
| 联网搜索/深度研究 | `/alice/comprehensive/search`、`/samantha/bing/web_search`、`/samantha/search/global_search`、`/samantha/search/video`、`/alice/message/deep_research/*`、`/alice/message/deep_search/get`、`/samantha/deep_research/*` | ❌ 不单独触发；模型自动搜索产生的非文本事件忽略（可 `--dump-events` 观察） |
| 联网结果引用 | `reference_block`、`/samantha/pages/search_reference_by_paragraph`、`/samantha/search/paper_reference` | ❌ 仅保留回答文本 |
| 文件/图片理解 | `/alice/resource/prepare_upload`、`/samantha/pages/upload_image`、`/samantha/media/get_upload_token`、`/samantha/code/upload`、`/samantha/image/ocr`、`/samantha/image/translate`、`/samantha/code/file_content/get` | ❌ 纯文本 v1 |
| 图片生成/编辑 | `skill_bar_button_3`（图片生成）、`/samantha/image/*`、`/samantha/pages/upload_image`、`/samantha/creation/artifact/*` | ❌ |
| 视频生成 | `skill_bar_button_17`（视频生成）、`/samantha/video/get_play_info`、`/samantha/video/query_video_gen_info`、`/alice/media/video_model` | ❌ |
| 音乐生成/播放 | `/alice/media/bigmusic/*`、`/alice/media/video_model`、`/alice/media/source/4` | ❌ |
| 语音/实时通话 | `/samantha/audio/asr`、`/samantha/audio/tts`、`/samantha/audio/sign`、`/alice/audio/rtc/token`、`/alice/audio/rtc/token_batch`、`/alice/audio/launch`、`/alice/audio/upload_file`、`/alice/audio/voice_feedback` | ❌ 纯文本 v1 |
| 记忆 | `/chat/memory/list`、`/chat/memory/delete`、`/chat/memory/clear`、`/alice/bot/list_memory`、`insert_memory`、`clear_memory`、`/alice/office/memory_event/list` | ❌（服务端默认记忆策略仍生效） |
| 技能/插件/智能体 | `/alice/bot/create`、`get_bot`、`get_bot_list_v2`、`update_bot`、`plugin_list`、`action_bar_v3/list`、`/samantha/skill/recommend` | ⚠️ 仅默认 bot 对话；不启用额外技能 |
| 分享 | `/alice/message/share/save`、`/alice/message/share/get`、`/samantha/thread/share/*`、`/im/message/share/*`、`/samantha/collection/share/create` | ❌ |
| 文档/Office/网盘 | `/alice/office/*`（105 个路径，含云盘同步、import、tool_local）、`/samantha/otter/*` | ❌ |
| 定时任务/服务端队列 | 前端路由 `/chat/cron-jobs`、`/chat/queue/*`（state/pause/resume/retry/reorder 等）、`/s2-server-queue-*` 前端模块 | ❌ |
| 账号/资料/偏好 | `/alice/profile/*`、`/alice/user/config/pull`、`/samantha/user/setting/*`、`/samantha/user/ab/get` | ❌（登录在可见浏览器完成） |
| 会员/订阅/订单/发票/支付 | `/alice/commerce/*`（sale/subscription/invoice/order/trade 等） | ❌（与命令行对话无关，未纳入） |

> 注：表中路径均为从当前 bundle 提取的字符串或模块名；很多接口需要登录/特定签名/特定版本，未逐个实测。CLI 只使用其中已实测到的 `/chat/completion`。

## 5. 为什么选择“页面内 fetch”而不是纯 HTTP 重放

- 纯 `requests`/`curl` 需要自己生成 `a_bogus`、维护 `msToken`、cookie、fp/device_id 等浏览器指纹，签名算法随版本变化且与页面 JS 强耦合。
- 直接驱动 UI 输入框虽然可行（实测输入框是 `tiptap ProseMirror` 的 `div[contenteditable=true]`，登录按钮 `data-testid="to_login_button"`，发送流程受弹窗/改版影响），但依赖 DOM 选择器更脆弱，也不利于拿到原始流。
- 页面内 `fetch` 兼得两者：请求由真实页面签名并携带已登录 cookie，响应是原始 SSE，解析稳定且能流式输出。
- 对网页风控而言，这仍是自动化访问；未登录/异常环境会收到 `710022004`（verify）或 `710022002`（频繁）。工具给出明确提示，不尝试绕过验证码或对抗风控。

## 6. 产物

- `doubao_cli.py`：单文件 CLI（约 1200 行），含 SSE 解析、会话存储、REPL、doctor/login，以及给 ESP32 等嵌入式设备使用的 `serve` HTTP 网关（headless 浏览器在网关机器上，设备只持网关 Token）。
- `direct/`：无网关直连方案（PC 仅首次登录/续期导出 Cookie，ESP32 MicroPython 本地纯算 `a_bogus` 后直接 HTTPS 请求 `/samantha/chat/completion`）；`doubao_signer.py` 纯算签名与公开参考实现逐字节一致，详见 `direct/README.md`。
- `research/web_endpoints.txt`：943 个候选 API/路由路径（来自当前 bundle 静态提取）。
- `research/analysis_stats.json`：文件大小、哈希、路径分类统计。
- `tests/test_parser.py`、`tests/test_gateway.py`、`tests/test_direct.py`：19 个离线单元测试（全部通过；网关测试使用 MockUI，不访问真实豆包；直连签名有固定向量与 MicroPython 端口一致性校验）。

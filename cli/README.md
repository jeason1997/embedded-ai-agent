# doubao-cli（非官方豆包网页版命令行客户端）

在终端里复用**已登录的豆包网页会话**对话：流式输出、多轮上下文、深度思考开关、交互式 REPL。不需要火山方舟 API Key。

> **性质与风险**：这是基于网页前端静态分析 + 浏览器页面上下文调用实现的非官方工具，不是字节跳动/豆包官方产品。它复用你本机的浏览器登录态，可能因网页改版、签名升级或风控策略失效；请仅用于个人学习/自用，遵守豆包用户协议，不要批量请求或用于商业分发。生产用途请改用火山方舟官方 API。

## 1. 已验证到哪一步

| 项目 | 状态 |
|---|---|
| 抓取入口与主 bundle、提取接口/功能地图 | 已完成（见 `FEATURES.md`、`research/web_endpoints.txt`） |
| 无头 Edge 打开 `https://www.doubao.com/chat/` | 已验证：页面加载、标题正常、`doctor` 通过 |
| 页面 fetch 签名 hook 生效 | 已验证：`window.fetch` 非 native；请求 URL 自动带 `a_bogus` |
| 页面内 `POST /chat/completion` + SSE 读取 | 已验证：未登录环境收到 HTTP 200 `text/event-stream`，解析到 `STREAM_ERROR`（710022004/710022002）与 `SSE_REPLY_END` |
| SSE 解析器（ACK/文本/思考/代码/错误/兜底快照） | 9 个解析/协议单元测试通过 |
| `serve` HTTP 网关（鉴权、会话映射、错误映射） | 2 个 MockUI 单元测试通过；未登录启动守卫实测 exit=3；登录后的真实端到端未验证 |
| 无网关直连签名器（`direct/doubao_signer.py`） | 与公开参考纯算实现 4 组 query/body 逐字节一致；`direct/esp32/main.py` 签名函数在固定种子/时间下与它一致；共 19 个单元测试通过 |
| 无网关直连 `/samantha/chat/completion`（真实登录态） | **已验证**：用已登录 Edge 的 Cookie/设备参数 + `direct/doubao_direct.py --method pure`，本地纯算 `a_bogus` 直连返回“成功”；带 `conversation_id` 续聊返回“成功” |
| ESP32 固件 `direct/esp32/main.py`（PC 精简模拟器） | **已验证**：`direct/simulate_esp32.py` 注入 MicroPython 模块 shim 后直接加载固件代码，真实 HTTPS 返回“模拟成功”；保存 `state.json` 后续聊返回“模拟成功”；**未烧录真实 ESP32 硬件** |
| 浏览器 Playwright CLI（`chat`/`serve`）的登录后回答流 | **未验证**（无独立 Playwright profile 登录回归）；本次真实账号验证走的是无网关直连 `direct/` |

## 2. 安装

要求 Python 3.10+（本机 3.14 实测）与 Playwright：

```powershell
cd F:\DeepSeek\doubao-cli
pip install -r requirements.txt
```

- Windows：直接用系统自带 Edge（`doctor` 会自动尝试 `msedge` → `chrome` → Playwright 自带 chromium），**不需要** `playwright install`。
- Linux / macOS：`pip install playwright` 后再执行 `playwright install chromium`（有 Chrome 亦可）。
- 也可以用 `.\run.cmd <参数>` 代替 `python doubao_cli.py <参数>`。
- 可选安装成命令：`pip install -e .`，之后可直接运行 `doubao-cli ...`。

## 3. 首次登录

```powershell
python doubao_cli.py login
```

会弹出一个 Edge/Chrome 窗口并打开豆包聊天页。在该窗口里点右上角“登录”，用豆包 App 扫码或按页面提示完成登录。工具每 2 秒检查一次登录 Cookie，成功后自动保存并关闭浏览器（默认最长等 300 秒，可 `--timeout 600`）。

登录态保存在本机 `~/.doubao-cli/browser-profile`（Windows 即 `C:\Users\<你>\.doubao-cli\browser-profile`）。**这个目录等同你的登录凭据，不要拷贝/上传/提交到仓库。**

检查环境：

```powershell
python doubao_cli.py doctor
```

期望输出：

```
Playwright : OK (browser=msedge)
Login      : 已登录
Fetch hook : active (a_bogus/msToken 由页面自动签名)
```

> 可用环境变量 `DOUBAO_CLI_HOME` 改变配置目录（例如放进加密盘）；`login`、`doctor`、`chat` 必须使用同一个值。`DOUBAO_CLI_BROWSER=msedge|chrome` 可强制浏览器通道。

## 4. 开始对话

单轮：

```powershell
python doubao_cli.py chat "用三句话解释 TCP 三次握手"
```

交互式 REPL：

```powershell
python doubao_cli.py chat
```

```
豆包 Web CLI 0.1.0 | 浏览器: msedge | 会话: default | conversation_id: (新对话)
输入 /help 查看命令，/quit 退出。
你> 你好，我叫小明
豆包（流式输出）……
你> 我叫什么？
```

多轮上下文：默认会话 `default`。每轮成功后会从 `SSE_ACK.ack_client_meta.conversation_id` 取得会话 ID 并保存到 `~/.doubao-cli/sessions.json`。下一轮请求只带 `conversation_id` 和新消息，**历史由豆包服务端维护，不在本地重发**——与网页版一致。

```powershell
python doubao_cli.py chat -s work "帮我写一份周报"
python doubao_cli.py chat -s work "改成更口语一点"     # 续聊 work 会话
python doubao_cli.py chat -s work --new "换个话题"      # 忽略旧 ID，开新对话
python doubao_cli.py chat --conversation 38427336493867522 "继续"
```

常用参数：

| 参数 | 作用 |
|---|---|
| `-s, --session NAME` | 本地会话名，默认 `default` |
| `--new` | 忽略该会话已保存的 `conversation_id`，新建对话 |
| `--conversation ID` | 直接指定网页版 `conversation_id`；新对话成功后终端会显示 ID，REPL 里用 `/id` 查看 |
| `--deep-think` / `--no-deep-think` | 开启/关闭深度思考（`option.need_deep_think`、`ext.use_deep_think`） |
| `--show-think` | 把思考过程增量写到 **stderr**（回答仍走 stdout，便于管道） |
| `--headed` | 显示浏览器窗口；遇到人机验证时使用 |
| `--timeout 300` | 等待回答的最大秒数 |
| `--raw` | 把每个 SSE 事件打印到 stderr（排查协议变动） |
| `--dump-events FILE` | 把原始 SSE 事件追加保存成 JSONL，便于反馈/调试 |
| `--bot-id ID` | 覆盖默认 bot（默认 `7338286299411103781`） |

REPL 命令：`/help`、`/new`、`/session [名字]`、`/sessions`、`/deep on|off`、`/think on|off`、`/id`、`/quit`。Ctrl+C 可中断等待。

会话管理：

```powershell
python doubao_cli.py sessions
python doubao_cli.py sessions --delete work
python doubao_cli.py sessions --clear     # 只清本地映射，不会删除豆包云端历史
```

## 5. 嵌入式设备（ESP32 等）无 GUI 方案：`serve` 网关

ESP32 本身跑不了 Edge/Chromium。**不要试图“伪造 Edge”或把网页签名 JS 移植到 QuickJS/JerryScript、硬编码 `a_bogus`**：签名与浏览器环境/Cookie/时间绑定，网页风控也在持续更新，这类对抗性做法既不稳定也有合规风险。可行且工程上干净的做法是把“浏览器 + 登录态”留在网关机器，ESP32 只调一个简单的 HTTP 接口：

```
ESP32 (WiFi + HTTPClient) --HTTP + Bearer 网关Token--> 网关机器（PC / Linux 小主机 / 树莓派）
                                                           └─ doubao_cli.py serve（headless Edge/Chromium，无需 GUI）
                                                                └─ 豆包网页版 /chat/completion
```

- 网关机器可以是你的电脑或树莓派 4/5 等 64 位 Linux 小主机；浏览器以 **headless** 方式运行，**不需要显示器和桌面**。Windows 用系统 Edge；Linux 可运行 `playwright install chromium`（或指定系统 Chrome：`DOUBAO_CLI_BROWSER=chrome`）。
- ESP32 固件只保存 WiFi 凭证和 `GATEWAY_TOKEN`，**不保存豆包 Cookie/API Key，也不运行浏览器**。
- 网关单进程同一时刻只处理一个对话请求（一个浏览器 page 的流状态不能并发复用），其余请求排队；不同设备的 `session` 不同，各自映射独立 `conversation_id`。需要高并发时请多开网关进程/多浏览器上下文，或改用官方 API。

在**网关机器**上启动（先完成上面的 `login`）：

```powershell
python doubao_cli.py serve --host 0.0.0.0 --port 8765 --token GATEWAY_TOKEN
```

- 省略 `--token` 且未设置 `DOUBAO_GATEWAY_TOKEN` 时会随机生成一个强 Token 并只打印一次；Token 至少 12 个字符。
- 默认 `--host 127.0.0.1` 仅本机；给 ESP32/局域网用必须显式 `--host 0.0.0.0`，并只在可信局域网使用/配置防火墙。跨公网请放在 HTTPS 反向代理后面。
- 接口：
  - `GET /health`（需 `Authorization: Bearer <token>`）→ `{"ok":true,"login":true,"busy":false,"browser":"msedge","version":"0.1.0"}`
  - `POST /chat`，请求 `{"text":"你好","session":"esp32-livingroom","deep_think":false}`，响应 `{"ok":true,"session":"...","answer":"...","conversation_id":"..."}`；`include_thinking:true` 可附带 `thinking`。错误返回 `{"ok":false,"error":"..."}`，HTTP 状态 400/401/429/502。

本机测试：

```powershell
curl.exe -s http://127.0.0.1:8765/health -H "Authorization: Bearer GATEWAY_TOKEN"
curl.exe -s http://127.0.0.1:8765/chat -H "Authorization: Bearer GATEWAY_TOKEN" -H "Content-Type: application/json" -d '{"text":"你好","session":"test"}'
```

ESP32 端完整示例见 [examples/esp32_doubao_gateway.ino](examples/esp32_doubao_gateway.ino)（ArduinoJson 7 + HTTPClient，填入 `WIFI_SSID/WIFI_PASSWORD/GATEWAY_HOST/GATEWAY_PORT/GATEWAY_TOKEN` 即可；该示例未在本机实机编译烧录）。它通过局域网 HTTP 调网关，因此 ESP32 不需要 TLS 根证书；跨公网请自行给网关加 HTTPS 并在 ESP32 端用 `WiFiClientSecure::setCACert()` 校验证书，切勿裸奔 `http://`。

如果不想在本地维护任何浏览器进程：直接改用火山方舟官方 API（前面讨论的 `https://ark.cn-beijing.volces.com/api/v3/chat/completions`），ESP32 用 TLS 直连或经你自己的后端转发，这才是官方支持的生产方案。

## 6. 无网关直连（PC 只负责登录/续期，ESP32 直接对话）

如果你明确不想要网关，也不接受设备端跑浏览器：**可以走本地纯算签名路线**。PC 只在首次登录或 Cookie 过期时使用一次；ESP32 运行时自己计算 `a_bogus`、直接 HTTPS 请求豆包：

```
PC：python doubao_cli.py login → export-session → session.json（Cookie+设备参数）
设备：ESP32 MicroPython ── HTTPS（本地纯算 a_bogus）──► www.doubao.com/samantha/chat/completion
```

详细步骤、协议字段、排错与安全限制见 [direct/README.md](direct/README.md)。最短路径：

```powershell
cd F:\DeepSeek\doubao-cli
python doubao_cli.py login
python doubao_cli.py export-session -o doubao_session.json

# 先在 PC 验证“无浏览器直连”能否用你的账号工作（必须先做）
python direct\doubao_direct.py doubao_session.json "你好，用一句话介绍自己"
# 若 pure 被拒，可再试历史 B3 模式（无 a_bogus，仅 X-Flow-Trace）
python direct\doubao_direct.py doubao_session.json --method b3 "你好"
```

PC 直连成功后，把 `direct/esp32/main.py`（先填 WiFi）和 `session.json` 拷到 ESP32-S3（建议带 PSRAM 的 MicroPython 固件），用 Thonny 或 `mpremote` 运行；设备会自动在 `state.json` 记住 `conversation_id`，`/new` 开新会话。之后 Cookie 过期时只需重新 `export-session` 并替换设备上的 `session.json`。

**实测结果（2026-12-22，使用本机已登录 Edge 的真实账号）：**

- PC 直连：`python direct\doubao_direct.py <session> --method pure "请只回复这两个字：成功"` → 回答 `成功`，`conversation_id=38461485375596802`；再带 `--conversation 38461485375596802` 问“我刚才让你只回复哪两个字？”→ 回答 `成功`。
- ESP32 固件精简模拟：`python direct\simulate_esp32.py <session> --state sim_state.json --new "请只回复这四个字：模拟成功"` → 回答 `模拟成功`，生成 `conversation_id=38461485443663874`；第二次从 `state.json` 读取会话 ID 问“刚才让你回复的四个字是什么？”→ 回答 `模拟成功`。该过程完全走 `direct/esp32/main.py` 的签名、HTTP、chunked、SSE 解析和状态保存代码。
- 结论：**无网关直连（纯算 a_bogus）+ PC 精简模拟环境验证成功**；真实 ESP32 上的 MicroPython 运行时/TLS/内存与芯片差异尚未实测。

**关键限制（请先看）**：

- 本次会话来自 Edge 已登录态（Edge 运行时会锁 Cookie DB，通过 DevTools 一次性取得请求 Cookie，并直接从页面请求里读取 `device_id/web_id/tea_uuid/fp/msToken`）；常规 `login` + `export-session` 命令的已登录端到端流程尚未用真实账号回归。续期时推荐直接 `python doubao_cli.py login` 重新扫码后用 `export-session` 导出（或复用你验证过的导出方式）。
- 若直连返回 `710022004 verify`（人机验证）或 `710022002`（风控），设备端同样过不了；此类验证无法在 ESP32 上完成，只能重新登录/等待风控解除或改用官方 API。
- 纯算签名依赖服务端未升级算法；重登录只换 Cookie，不修复算法升级。升级时需更新 `doubao_signer.py` 与固件里的签名实现。
- `direct/esp32/main.py` 已在 PC 精简模拟器（CPython + MicroPython shim）上跑通，但未在真实 ESP32 硬件上烧录验证；ESP32-S3+PSRAM 更稳，响应体上限 200KB，仅文本对话。
- `session.json` 是明文登录凭据；设备端 `ssl.wrap_socket` 默认不一定校验证书，敏感环境请使用官方 API 或自行加固 TLS/启用 Flash Encryption。

## 7. 它到底怎么工作

```
doubao_cli.py
  └─ Playwright persistent context（本机 Edge，~/.doubao-cli/browser-profile）
       └─ 打开 https://www.doubao.com/chat/  ← 已登录 cookie
            ├─ 页面 webmssdk hook window.fetch，自动给同源请求加 a_bogus/msToken
            └─ page.evaluate(fetch('/chat/completion?...', {body: payload}))
                 └─ SSE: SSE_ACK(conversation_id) → STREAM_CHUNK / CHUNK_DELTA → SSE_REPLY_END
                      └─ Python 轮询 window.__doubaoCli.events → 解析 → 实时写 stdout
```

源码入口：

- `build_payload()`：请求体（`client_meta`、`messages[].content_block[block_type=10000].content.text_block.text`、`option.need_deep_think`、`option.need_create_conversation`、`option.sse_recv_event_options.support_chunk_delta`、`ext.fp/use_deep_think`）。
- `START_FETCH_JS`：页面上下文 fetch + SSE 帧解析（`event:`/`data:`/`id:`）。
- `process_sse_event()` / `render_final()`：事件 → 文本/思考/代码/会话 ID/错误。
- `ChatUI.send()`：发起一轮对话、轮询事件、实时打印、返回完整回答。

## 8. 调试与常见问题

| 现象 | 处理 |
|---|---|
| `错误：未检测到豆包登录态` | 运行 `python doubao_cli.py login`；确认 `login` 与 `chat` 用同一 `DOUBAO_CLI_HOME` |
| `code=710022004 ... type=verify`（人机验证） | 运行 `login` 在可见窗口完成登录/验证；或 `chat --headed` 打开可见浏览器，先在页面里正常聊一句/完成验证，再回终端重试；降低频率 |
| `code=710022002 当前服务访问频繁` | 请求过快/环境异常，等待几分钟，避免连续请求；也可 `--headed` |
| `Fetch hook NOT detected` | 页面尚未初始化完成或网络异常；重跑 `doctor`，必要时 `doctor --headed` 看页面状态 |
| `没有从 SSE 事件中提取到回答文本` / 输出为空 | 协议可能变化：`--raw --dump-events events.jsonl` 保存事件；检查是否只有思考/工具事件；把事件样例反馈给开发者 |
| 想确认会话 ID | REPL 输入 `/id`；或 `sessions` 查看 `conversation_id` |
| 回答到一半停了 | 检查 `--timeout`（默认 300s）；`--raw` 看是否有 `STREAM_ERROR`；加 `--show-think` 看是否仍在思考 |
| 深度思考没输出思考过程 | 思考块协议是 best-effort 解析；先用 `--raw` 确认是否有 `thinking_block` / `CHUNK_DELTA` 事件 |
| 弹窗广告/下载提示 | 可见窗口里手动关闭即可，不影响页面内 fetch |

## 9. 当前限制（v0.1）

- 仅文本对话。文件/图片上传、联网搜索开关、图片/视频/音乐生成、语音/ASR/TTS、记忆管理、分享、消息导出、停止/重新生成、历史会话列表等**网页功能已提取但尚未在 CLI 实现**（详见 `FEATURES.md` 功能地图）。
- 思考过程、代码块、工具事件的解析属于对当前 bundle 的逆向推断；正常文本回答流是主路径。
- `conversation_id` 依赖从 `SSE_ACK.ack_client_meta` 提取；若某版本不再返回，本地会提示并退化为下一轮开新会话。
- `serve` 网关单进程串行处理对话请求；网关机器上的 Chromium/Edge 仍需要几百 MB 级内存与完整系统库（不要试图在 ESP32 上跑）。网关的成功回答链路未单独端到端验证。
- 无网关直连（`direct/`）的 PC 客户端与 ESP32 固件精简模拟器已在真实登录态下验证成功；真实 ESP32 硬件运行仍**未验证**。它会随豆包签名升级而失效，且 `session.json` 需要由 PC 重新导出。
- 非官方接口随时可能变化。遇到问题先跑 `doctor`，再保留 `--raw --dump-events` 的输出定位。

## 10. 产物清单

- `doubao_cli.py`：CLI 主程序（单文件）。
- `README.md`：本文件。
- `FEATURES.md`：网页版功能提取报告（含协议、事件枚举、功能地图）。
- `research/web_endpoints.txt`：从当前 bundle 静态提取的 943 个候选 API/路由路径。
- `research/analysis_stats.json`、`research/live_observations.md`：指纹、统计与实测记录。
- `examples/esp32_doubao_gateway.ino`：ESP32 调 `serve` 网关的 Arduino 示例（未在实机编译烧录）。
- `direct/doubao_signer.py`：独立纯 Python `a_bogus` 签名器（SM3/RC4/混淆/自定义 base64）。
- `direct/doubao_direct.py`：PC 侧无浏览器直连验证客户端（`/samantha/chat/completion`，支持 `pure`/`b3`）。
- `direct/esp32/main.py`：ESP32/ESP32-S3 MicroPython 无网关直连固件脚本（未在真机运行）。
- `direct/simulate_esp32.py`：在 PC 上加载同一份固件代码的“ESP32 精简环境”模拟器（MicroPython 模块 shim + 真实 HTTPS），已用于本次可行性验证。
- `direct/README.md`：无网关直连部署、续期、协议与安全限制说明。
- `tests/test_parser.py`、`tests/test_gateway.py`、`tests/test_direct.py`：离线单元测试（共 19 项）。

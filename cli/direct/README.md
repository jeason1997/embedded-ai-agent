# 无网关直连模式：PC 只登录一次，ESP32 自己算签名直接对话

这个目录解决的是“**不要网关、不要设备端浏览器**”的部署：

```
首次/续期：PC 上的 Edge/Chrome 登录豆包网页 → doubao_cli.py export-session → session.json（Cookie + 设备参数）
运行时：  ESP32 (MicroPython) ──HTTPS(纯算法 a_bogus)──► www.doubao.com/samantha/chat/completion
```

设备端不运行 Edge/Chromium/Node，也不把 PC 当网关；PC 只在登录或 Cookie 过期时用一次，导出新的 `session.json` 拷给设备即可。会话上下文由豆包服务端的 `conversation_id` 维持，设备在 `state.json` 里记住它。

> 这是非官方逆向协议（`/samantha/chat/completion` + 本地纯算 `a_bogus`）。**已在 2026-12-22 用本机已登录 Edge 的真实账号验证成功**：PC 直连和 ESP32 固件精简模拟器都能正常回答并续聊（结果见第 5 节）。真实 ESP32 硬件仍未烧录验证；请先用第 1 步的 PC 验证客户端拿你的账号试通，再烧录到设备。

## 0. 目录与文件

| 文件 | 作用 |
|---|---|
| `doubao_signer.py` | 纯 Python `a_bogus` 签名（SM3 + RC4 + 混淆 + 自定义 base64），无浏览器/Node 依赖。已与公开参考实现 `5201213/doubao-free-api` 的 `pure_signer.py` 在固定随机种子/时间下逐字节比对一致。 |
| `doubao_direct.py` | PC 侧直连验证客户端：读 `session.json`，本地签名，HTTPS POST `/samantha/chat/completion`，解析三层 SSE 并输出回答。 |
| `esp32/main.py` | ESP32/ESP32-S3 **MicroPython** 固件脚本：内嵌同一套签名/请求/SSE 解析，设备直接联网对话。 |
| `../doubao_cli.py export-session` | 从已登录的 Playwright 浏览器配置导出 Cookie/设备参数。 |

## 1. PC 上导出登录态并验证直连（必须先做）

```powershell
cd F:\DeepSeek\doubao-cli
python doubao_cli.py login
python doubao_cli.py export-session -o doubao_session.json
```

`export-session` 会从 `~/.doubao-cli/browser-profile` 读取已登录的 Cookie（`sessionid` 等）、`device_id/web_id/fp`，写出 `doubao_session.json`。**该文件等同账号凭据，务必保密。**

> 本次实测用的 session 来自本机已登录 Edge 的现有 profile（Edge 运行时 Cookie DB 被锁，用 DevTools 一次性取得 Cookie，并读取页面请求里的 `device_id/web_id/tea_uuid/fp/msToken`）。`login`/`export-session` 命令的常规路径尚未用真实账号端到端回归；如果你已有可用 `session.json`，可直接从第 1 步的验证命令开始。

先用 PC 无浏览器直连验证（不经过 `serve`）：

```powershell
# 默认 pure：本地生成 a_bogus
python direct\doubao_direct.py doubao_session.json "你好，用一句话介绍自己"

# 如果 pure 被拒，可试历史 B3 模式：不生成 a_bogus，只用 X-Flow-Trace 头
python direct\doubao_direct.py doubao_session.json --method b3 "你好"
```

成功时输出回答，并在 stderr 给出：

```
[direct] conversation_id=38427336493867522 answer_chars=... thinking_chars=...
```

续聊：

```powershell
python direct\doubao_direct.py doubao_session.json --conversation 38427336493867522 "继续"
```

可选参数：`--deep-think` 开启深度思考；`--raw` 打印原始 SSE 行；`--timeout 180`。

### 常见失败

| 输出 | 含义与处理 |
|---|---|
| `code=710022002 msg=当前服务访问频繁，请稍后重试` | 风控限流/环境被判定异常。等待、换网络、重新登录/导出后再试。未登录探针也返回这个 code，所以不能把它当成签名通过的证据。 |
| `code=710022004 ... verify` | 要求人机验证；设备无法完成，请先在 PC 网页登录环境正常使用一段时间/Cookie 刷新后再导出。 |
| `HTTP 401/403` 或返回 JSON `code`/`msg` | 登录 Cookie 过期或格式变化；重新 `doubao_cli.py login` + `export-session`。 |
| 有 SSE 但 answer 为空 | 协议可能升级；用 `--raw` 看事件内容，可能需要更新签名或解析。 |

## 2. 烧录/运行到 ESP32（MicroPython）

推荐 **ESP32-S3 + PSRAM**（如 N16R8；TLS + JSON + 纯 Python 签名需要一定堆）。标准 MicroPython ESP32 固件即可（`esp32s3` 的 SPIRAM 版本按你的模组选择），可用 Thonny 或 `mpremote`。

1. 编辑 `direct/esp32/main.py` 顶部的 `WIFI_SSID` / `WIFI_PASSWORD`（也可以自己在 `boot.py` 连 WiFi，留占位符即可）。
2. 把 `main.py` 和 `doubao_session.json` 拷到设备根目录，改名为 `session.json`：

```powershell
pip install mpremote
mpremote connect COM_PORT cp direct\esp32\main.py :main.py
mpremote connect COM_PORT cp doubao_session.json :session.json
mpremote connect COM_PORT run main.py
```

（`COM_PORT` 例如 `COM5`；也可用 Thonny 的“文件”面板拖拽保存，然后软复位。设备会在根目录自动创建 `state.json` 记住 `conversation_id`。）

3. 串口/REPL 中出现 `WiFi OK ...` 和 `Doubao direct ready` 后直接输入中文回车；`/new` 开新对话，`/id` 查看会话 ID，`/quit` 不可用（直接 Ctrl+C/复位）。

### 设备端协议细节（`direct/esp32/main.py`）

- 请求：`POST https://www.doubao.com/samantha/chat/completion?<params>&a_bogus=<sig>`
  - params 顺序：`aid=497858, device_id, device_platform=web, language=zh, pc_version=3.17.3, pkg_type=release_version, real_aid=497858, region=CN, samantha_web=1, sys_region=CN, tea_uuid, use-olympus-account=1, version_code=20800, web_id, web_tab_id, msToken`。
  - 若无 `msToken`，用随机 172 字符 base64url 风格值（与参考实现一致）。
  - Header：`Cookie`（导出的完整 doubao.com Cookie）、`User-Agent`（必须与签名用的 UA 相同；导出文件里是 Chrome/135 Windows UA）、`Origin`、`Referer`、`agw-js-conv: str`、`Accept: text/event-stream`、`X-Flow-Trace`（随机 trace_id/span_id JSON）。
  - 请求体（紧凑 JSON，连同这个精确字符串做签名）：`bot_id=7338286299411103781`，`completion_option{is_regen:false,with_suggest:false,need_create_conversation,launch_stage:1,use_auto_cot:false,use_deep_think}`，`conversation_id`（新对话为 `"0"`），`local_conversation_id`，`local_message_id`，`messages:[{content:"{\"text\":\"...\"}",content_type:2001,attachments:[],references:[]}]`，`ext:{fp,use_deep_think?}`。
- 响应：SSE `data: {event_type, event_data}`，`event_data` 是 JSON 字符串需二次解析：
  - `event_type=2001`：`event_data.message.content_type in (10000,2001,2008,2071)` 时取 `message.content`（字符串或对象）里的 `text`/`thinking`；`content_type=2008` 且无独立 thinking 时把 text 当思考过程。
  - `event_type=2003`：结束。
  - `event_type=2005`：错误（读 `error_detail.code/message` 或 `code/message`）。
  - `event_data.conversation_id` 保存为下一轮 `conversation_id`。
- 签名算法 `long_a_bogus(query, body_json, {"userAgent": ua})`：与 `doubao_signer.py` 完全一致；默认参数 `pageId=26930, aid=497858, sdkVersion=1.0.1.20-alpha.14, env=[0,0,0,0,79], screen=0|0|0|0|1440|900|1440|900|MacIntel`。如果服务端升级了签名版本/参数，需要更新固件里的算法常量。
- B3 备选：`main.py` 顶部 `SIGN_METHOD = "pure"` 改为 `"b3"`，则不生成 `a_bogus`、只带 `X-Flow-Trace` 与公共参数（与 PC `--method b3` 对应）。本次真实登录态只验证了 `pure`（推荐）；`b3` 仅在 guest 风控环境中测过，未作为登录态主路径。

## 3. 续期（Cookie 过期/被要求重新登录）

PC 上重新执行：

```powershell
python doubao_cli.py login          # 弹浏览器扫码/验证
python doubao_cli.py export-session -o doubao_session.json
mpremote connect COM_PORT cp doubao_session.json :session.json
```

设备上的 `state.json`（conversation_id）可保留；新 Cookie 生效即可继续旧会话。**注意：重登录只刷新 Cookie，不会修复签名算法变更；如果豆包升级了 `a_bogus`，需要更新 `main.py` 的签名实现。**

## 4. 安全与限制（务必阅读）

- `session.json` 含 `sessionid` 等明文凭据；不要提交仓库、发群或放到共享存储。设备被物理接触时可读 Flash；高安全场景应启用 ESP32 Flash Encryption 或不要采用此方案。
- 设备端 TLS：MicroPython 的 `ssl.wrap_socket` 在 ESP32 上通常不做完整证书链校验，存在中间人风险；局域网抓包/劫持可窃取 Cookie。生产或敏感环境建议改用官方 API，或在固件中配置可验证的 TLS。
- MicroPython `main.py` **未在真实 ESP32 硬件上运行过**；但已在 PC 精简模拟器 `simulate_esp32.py` 中通过 MicroPython 模块 shim 加载同一份固件代码，并用真实登录态完成 HTTPS 对话与续聊（见第 5 节）。烧录后如遇内存不足（MemoryError）请使用带 PSRAM 的 ESP32-S3 或减少单次输出长度/改用 C 实现。
- 响应体在 MCU 上整段缓存（`MAX_RESPONSE_BYTES=200000`），不支持语音、图片、文件上传、搜索开关等；长回答或深度思考可能超内存/超时（`HTTP_TIMEOUT=120`）。
- 纯算签名与 B3 都是对非官方网页/桌面接口的逆向利用，可能随服务端更新失效，也可能触发账号风控；请仅用本人账号、低频自用，遵守豆包用户协议。要稳定长期运行，仍建议官方火山方舟 API。

## 5. 本目录的验证范围

| 项目 | 结果 |
|---|---|
| 我们的 `doubao_signer.py` vs 参考 `pure_signer.py`（同一随机种子/固定时间，4 组 query/body） | 逐字节相同（172/176/176/184 字符） |
| `esp32/main.py` 的签名函数 vs `doubao_signer.py`（默认参数、固定种子/时间） | 相同 |
| 单元测试（含固定签名向量、URL 规范化、SSE 解析、MicroPython 端口一致性、chunked 解码） | 全部通过（总计见主 README） |
| PC 直连客户端对真实端点（未登录 guest Cookie） | HTTP 200 text/event-stream；`event_type=2005 code=710022002 block`（风控），`pure` 与 `b3` 均同；篡改/去掉 `a_bogus` 也同，故无法据此证明签名被接受 |
| `esp32/main.py` 网络路径经 CPython socket/ssl shim 对真实端点 | 同样得到 200 + 710022002 block，说明请求构造/HTTP/TLS 读取/chunked/SSE 解析可走通 |
| 真实登录账号直连成功回答（PC `doubao_direct.py --method pure`） | **已验证**：回答“成功”，`conversation_id=38461485375596802`；带该 ID 续聊回答“成功” |
| ESP32 固件精简模拟（`simulate_esp32.py` 加载 `esp32/main.py`） | **已验证**：回答“模拟成功”，`conversation_id=38461485443663874`；`state.json` 续聊回答“模拟成功” |
| MicroPython 真机运行（ESP32 硬件） | **未验证**（逻辑/网络/解析已在 PC 精简模拟器跑通） |

实测命令（session 文件由已登录 Edge 的 Cookie/设备参数生成，未提交到仓库）：

```powershell
python direct\doubao_direct.py <session.json> --method pure "请只回复这两个字：成功"
python direct\doubao_direct.py <session.json> --conversation 38461485375596802 "我刚才让你只回复哪两个字？只回答那两个字"
python direct\simulate_esp32.py <session.json> --state sim_state.json --new "请只回复这四个字：模拟成功"
python direct\simulate_esp32.py <session.json> --state sim_state.json "刚才我让你回复的四个字是什么？只回复那四个字"
```

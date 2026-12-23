# Embedded AI Agent 终端

终端只连接局域网中已烧录的[设备](../firmware/)。设备负责访问 AI 服务、处理图片引用和维护会话。CLI 不载入模型密钥或浏览器登录态，也不会在本机请求图片。无法连接设备或设备报告错误时，命令会返回非零退出码。

## 连接设备

在项目根目录使用 Python 3.10 或更高版本。将示例 IP 换成设备串口打印的实际地址。

```powershell
python -m pip install -r cli/requirements.txt
$env:DEVICE_WS = "ws://192.168.1.42:8080/ws"
python -X utf8 cli/device_cli.py info
python -X utf8 cli/device_cli.py chat "你好"
python -X utf8 cli/device_cli.py chat
```

也可运行 `cli\run.cmd info`，或在根目录执行 `python -m pip install ./cli` 后使用 `embedded-ai info`。单次指定地址时，参数放在子命令前面。

```powershell
python -X utf8 cli/device_cli.py --device-ws ws://192.168.1.42:8080/ws info
```

地址优先级依次为 `--device-ws`、`DEVICE_WS`、旧变量 `ESP32_VOICE_WS`。只接受 `ws://<局域网 IPv4 地址>:8080/ws`，限于 `10.0.0.0/8`、`172.16.0.0/12`、`192.168.0.0/16`。连接使用明文 WebSocket，请在可信网络中核对设备地址。能力查询用于判断协议兼容性，无法验证硬件身份。

## 对话

每轮先请求设备的 `capabilities`。收到设备确认后，CLI 发送 `text` 消息并指定 `tts: false`。终端实时打印 `delta`，收到 `assistant` 和 `idle` 后完成。语音交互请使用[Web 端](../web/)或板载麦克风和扬声器。

- `chat` 不带文本时进入交互模式，`/id` 查看设备返回的会话 ID，`/new` 让下一条消息开启新会话，`/quit` 退出。CLI 只在本次进程中保存 ID。
- 单次对话的回答输出到标准输出。如设备返回会话 ID，CLI 将其打印到标准错误。能否继续旧会话取决于设备所用的 AI 服务和固件配置。
- 仅当 `info` 返回 `image: true` 时可随单条消息指定 `--image-url`。使用 AI 服务可以访问的 HTTPS 图片地址。

```powershell
python -X utf8 cli/device_cli.py chat --conversation "替换为实际会话ID" "继续"
python -X utf8 cli/device_cli.py chat --image-url "https://example.com/photo.jpg" "描述图片"
```

文本、图片地址上限分别为 1800 和 768 个 UTF-8 字节，编码后的整帧上限为 4096 字节。设备正在处理其他请求时，请等上一轮完成再发送。

## 测试

在根目录运行 `python -m unittest discover -s cli/tests -v` 检查地址约束、帧编码和答复解析。测试不连接设备或服务。实机验收需用上面的 `info` 与 `chat` 命令，并同时观察设备串口。

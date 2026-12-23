# Embedded AI Agent

在嵌入式设备上运行对话客户端。ESP32 负责连接 AI 服务、组织会话、流式收发语音和文字。大模型推理、语音识别和合成由所选的云服务完成。

**只有固件能访问 AI 服务。** 电脑可用作麦克风、扬声器、键盘和屏幕。对话记录保存在设备 Flash，各交互端共用。设备离线后，已打开的网页只能显示内存中的内容，无法读取更多历史、提问或朗读。板载 I2S 模式可以脱离电脑独立工作。

```text
Web / CLI  ──局域网 /ws──┐
串口、板载麦克风和功放 ────┴─► 设备上的对话核心 ──► 对话服务（豆包、千问、DeepSeek）
                                 ↕
                            语音服务（可选豆包 ASR / TTS）
```

## 选择构建组合

在 ESP-IDF 5.3.5 环境中进入 [firmware/](firmware/)。目前有 ESP32-C3 和 ESP32-S3 两份引脚配置，默认分区按 4 MiB Flash 设计。

首次使用将 [main/device_config.example.h](firmware/main/device_config.example.h) 复制成 `main/device_config.h`，填写 Wi-Fi 和所选服务的参数。已有旧版 `cli/direct/esp32_idf/main/device_config.h` 时可直接沿用，固件优先读取新位置。不要用模板覆盖已有凭据。

| 构建参数 | 可选值 | 行为 |
| --- | --- | --- |
| `IDF_TARGET` | `esp32c3`、`esp32s3` | 必须指定芯片，自动选择对应的板级配置 |
| `AGENT_CHAT` | `doubao`、`qwen`、`deepseek` | 默认豆包，每次构建选一种对话服务 |
| `AGENT_SPEECH` | `auto`、`doubao`、`none` | 默认 `auto` 仅为豆包对话启用豆包语音。其他对话服务可以显式配豆包语音 |
| `AGENT_WEB` | `ON`、`OFF` | 默认开启设备的 `ws://<设备 IP>:8080/ws`。关闭后 Web 和 PC CLI 都无法连接 |
| `AGENT_AUDIO_RATE` | `12000`、`16000`、`24000` | 默认 12 kHz，控制板载 I2S 和 Web 兼容模式的 PCM 输出。原样转发的 Opus 不受此选项影响。麦克风固定 16 kHz |
| `AGENT_I2S` | `auto`、`on`、`off` | 默认跟随本地 `AUDIO_I2S_ENABLED`，模板为关闭。开启前请核对接线和语音配置 |
| `AGENT_CONFIG_DIR` | 包含 `device_config.h` 的目录 | 可选，优先于新旧默认目录，适合为不同开发板单独维护配置 |

每组参数使用独立的 `-B` 目录，避免跨芯片复用固件、CMake 缓存和 `sdkconfig`。下列命令任选一条。

```sh
# ESP32-C3，豆包对话和语音，Web 麦克风与扬声器
idf.py -B build/c3 -D IDF_TARGET=esp32c3 build

# ESP32-S3，千问文字与图片链接，不启用语音
idf.py -B build/s3-qwen -D IDF_TARGET=esp32s3 -D AGENT_CHAT=qwen build

# ESP32-C3，DeepSeek 对话，豆包识别和朗读，同时支持 Web 与 I2S
idf.py -B build/c3-dual -D IDF_TARGET=esp32c3 -D AGENT_CHAT=deepseek -D AGENT_SPEECH=doubao -D AGENT_I2S=on build

# ESP32-S3，千问对话，豆包语音，只保留板载 I2S 和串口
idf.py -B build/s3-local -D IDF_TARGET=esp32s3 -D AGENT_CHAT=qwen -D AGENT_SPEECH=doubao -D AGENT_I2S=on -D AGENT_WEB=OFF build
```

**首次升级到设备历史版时，必须同时烧录新分区表和应用。** [分区表](firmware/partitions.csv) 把 `factory` 调整为 2 MiB，新增 1 MiB `chat_history`。沿用刚才的构建目录，将 `PORT` 换成实际串口，用 `flash` 完成升级。不要运行 `erase-flash`，也不要只刷应用。串口日志中的 `[wifi] got ip` 给出设备地址。

```sh
idf.py -B build/c3 -p PORT flash monitor
```

### 服务配置

| 服务 | 本地配置 | 当前能力 |
| --- | --- | --- |
| 豆包 | 模板中的 `DOUBAO_*` 与可选 `DEFAULT_CONVERSATION_ID` | 网页协议流式文字，保留服务端会话 ID。语音使用 VoiceGenie，需有效登录态和 UID。非官方协议可能随服务变更 |
| [千问](https://help.aliyun.com/zh/model-studio/qwen-api-via-openai-chat-completions) | `QWEN_API_KEY`，可选北京地域 `QWEN_WORKSPACE_ID` | 默认 `qwen3-vl-plus`，流式文字和单张 HTTPS 图片链接。切换到纯文字模型时设置 `QWEN_IMAGE_ENABLED 0` |
| [DeepSeek](https://api-docs.deepseek.com/zh-cn/) | `DEEPSEEK_API_KEY` | 默认 `deepseek-flash`，此适配器启用流式文字 |

千问和 DeepSeek 的纯文字构建只需要各自的密钥与 Wi-Fi。组合语音时还需填写豆包语音配置。麦克风音频发给豆包，识别文字发给所选对话服务，需要朗读时回答文字再交给豆包合成。两种兼容接口只在板上内存保留一个活动会话最近两轮的有限文字。重启或切换到失效会话后会返回新 ID。

## 使用

- **Web** 在仓库根目录运行 `python -X utf8 web/server.py --device-ws 192.168.1.50`，将示例 IP 换成设备地址。浏览器从 [电脑本机页面](http://127.0.0.1:8766/) 加载界面，直接通过局域网连接 ESP32，自动打开设备上最近的对话。详见 [Web 指南](web/README.md)。
- **终端** 安装 `cli/requirements.txt`，使用 [CLI 指南](cli/README.md) 中与固件匹配的 WebSocket 地址。新客户端接入会接替原来的页面连接。
- **板载** 串口输入文字、`/new` 或 `/id`。启用 I2S 与语音后，`/talk` 开始采集，停顿后自动结束，也可输入 `/stop`。设置 `AUDIO_I2S_AUTO_LISTEN 1` 可上电自动监听。详见 [接线与语音流程](docs/VOICE.md)。

**Web 自动朗读**　设备启用语音合成后，文字、图片提问和麦克风提问的回答都会自动播放。播放时可点回答下方的扬声器停止，也可直接发送下一条消息或点麦克风打断。页面先停止播放，等设备结束上一轮再提交新请求。用麦克风时请等到页面显示“正在聆听”再说话。

**朗读方式随服务组合变化。** 豆包对话搭配豆包语音时，新回答按消息 ID 原生朗读，无需向语音服务重传全文。原生朗读失败不会自动改发文字。千问、DeepSeek 和没有消息 ID 的旧记录使用文本合成。CLI 默认只请求文字。

支持 Opus 解码的浏览器可直接播放 ESP32 转发的豆包 Ogg/Opus 音频，减少板上解码和局域网流量。未协商此格式时，设备仍输出 PCM。详见[音频传输和播放](docs/VOICE.md#音频传输和播放)。

**设备历史**　固件按完整问答保存已确认的文字及可用的朗读 ID。每轮问答的 UTF-8 正文合计最多 128 KiB，空间不足时按写入顺序淘汰最早的完整轮次。打开页面和重读回答不会创建新对话。电脑不持久化聊天记录。模型的上下文仍由各服务适配器管理。

**仅在可信局域网使用。** 设备的 WebSocket 使用明文且未启用客户端身份认证，能连接设备的客户端也能读取和删除历史。`chat_history` 分区未加密，文本合成的自动朗读还会在 `tts_spool` 分区暂存回答。登录凭据和 API Key 会编入固件。不要分享本地配置、固件镜像、构建目录或 Flash 备份。独立运行时可关闭 Web。

## 扩展范围

目前支持按轮次进行语音对答、文字、图片链接理解和朗读。屏幕可以通过交互端的事件接口接入。GPIO 操作、任务调度和模型工具调用尚未实现。

## 升级与验证

请配套更新固件和页面。页面通过 `capabilities` 查询设备能力，使用 `history` 读取和删除设备记录，使用 `interrupt` 打断朗读。本机 Python 服务不提供历史、聊天或语音转发接口。旧版电脑和浏览器里的历史不会自动迁入设备。

在仓库根目录运行离线检查。最后一项使用公开配置模板做交叉编译，不烧录设备。

```sh
python -X utf8 -m unittest discover -s tests
python -X utf8 -m unittest discover -s cli/tests
python -X utf8 -m unittest discover -s web/tests
node --test web/tests/protocol.test.cjs web/tests/markdown.test.cjs web/tests/history.test.cjs web/tests/ogg-opus.test.cjs web/tests/opus-playback.test.cjs
bash firmware/host_tests/run_host_tests.sh
bash firmware/host_tests/build_matrix.sh
```

主机 C 测试依赖 GCC、pkg-config、libopus-dev 及 cJSON（可用 ESP-IDF 自带版本）。交叉编译需先激活 ESP-IDF。上述测试不向云端发请求。真机验收步骤、接口、目录和扩展方法见 [架构说明](docs/ARCHITECTURE.md)。

## 可选 Lua 自动化

使用 AGENT_LUA=ON 开启设备端驱动、AI 生成和后台任务。见[语音控制、安装、回滚与真机验证](docs/SCRIPT_RUNTIME.md)。

# Architecture: Embedded AI Agent

## Goals

- Core runs on an embedded MCU (currently ESP32-C3, later other ESP32/S3 or other targets).
- AI providers are replaceable: **Doubao is the first provider**, not the product boundary. DeepSeek/GPT and other ASR/TTS/LLM providers are future adapters.
- Audio I/O frontends are replaceable: local I2S microphone/speaker for the standalone device; the browser microphone/speaker for debug sessions. Both feed the same PCM pipeline in the firmware.
- The computer-based web UI is only a debug surface. It must not become the runtime dependency for the final product.

## Target dataflow

```text
Audio input frontend
  ├─ I2S microphone (16 kHz mono PCM)
  └─ Web microphone (browser PCM -> WebSocket -> ESP32)
              │
              ▼
        Audio input adapter ──► Provider ASR (Doubao now; DeepSeek/GPT later)
              │
              ▼
        Transcript text
              │
              ▼
        Provider Chat (text / image / tools)
              │
              ▼
        Assistant text
              │
              ▼
        Provider TTS (Doubao voicegenie now; others later)
              │
              ▼
        Ogg/Opus decode on ESP32 (libogg + libopus)
              │
              ▼
        Audio output adapter
          ├─ I2S amplifier/speaker
          └─ Web speaker (ESP32 PCM -> WebSocket -> browser AudioContext)
```

## Current implementation state

| Module | Location | State |
|---|---|---|
| ESP32 WiFi / SNTP / serial console | `cli/direct/esp32_idf/main/app_main.c` | implemented, tested on real C3 |
| Doubao pure-C a_bogus + HTTP SSE chat | `a_bogus.c`, `app_main.c` | implemented, tested on real C3 |
| Doubao image skill | `app_main.c`, web | tested (web and device path) |
| ESP32 WebSocket PCM echo bridge | `app_main.c` (`/ws` on port 8080) | implemented, tested with real AirPods mic / default output |
| libopus / libogg components | `esp32_idf/components/{opus,ogg}` | added, builds, not yet used by voice pipeline |
| ESP32 Doubao ASR (voicegenie, request_type=3) | not implemented | protocol captured, pending |
| ESP32 Doubao TTS (voicegenie) + Ogg/Opus decode | not implemented | protocol captured, pending |
| I2S audio frontend | not implemented | pending (hardware wiring needed) |
| Web debug front-end | `web/` | implemented: chat, image, code, pagination, remote TTS, audio bridge page |
| CLI direct client / signer / simulator | `cli/direct`, `cli/doubao_cli.py` | implemented for Doubao; used for protocol validation |

## Provider abstraction (planned)

```
provider_api:
  asr_open/feed/finish/result      (PCM -> text)
  chat_stream(text, history)       (SSE / JSON -> text, images)
  tts_open/feed/result/close       (text -> encoded audio frames)
```

- `provider_doubao` is the current implementation: a_bogus signing, `/samantha/chat/completion`, voicegenie ASR/TTS.
- Future providers add separate directories, e.g. `cli/providers/deepseek/`, `cli/providers/openai/`, and firmware components `provider_deepseek`/`provider_openai`.
- The engine/state machine and audio adapters must not contain Doubao-specific branches; protocol, authentication, signing, and payload building stay inside each provider.

## Audio frontend interface (firmware)

```c
typedef struct audio_frontend {
    int (*read_pcm)(int16_t *buf, size_t samples);       /* I2S or Web input */
    int (*write_pcm)(const int16_t *buf, size_t samples);/* I2S or Web output */
    void *ctx;
} audio_frontend_t;
```

- Web frontend: binary WebSocket frames; input 16 kHz mono S16LE (480 samples / 960 B / 30 ms); output currently 16 kHz loopback; target output is decoded 24 kHz mono PCM from provider TTS.
- I2S frontend: same PCM contracts; output routed to I2S DAC/amp instead of WebSocket.

## Notes / constraints

- ESP32-C3 has no PSRAM. The reference project proves Opus decode at 24 kHz mono runs on C3; memory pressure comes from stacks and concurrent TLS/WS buffers, so ASR WS, chat HTTP, and TTS WS should be sequential and buffers reused/released.
- Doubao web TTS returns Ogg Opus pages (`OggS`); port must demux Ogg pages before `opus_decode` (unlike the reference project's raw Opus packets).
- Browser audio capture/playback is allowed only as an audio frontend for debug. It must not perform ASR, TTS synthesis, or Opus decoding on behalf of ESP32.

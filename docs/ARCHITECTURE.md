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
| ESP32 WebSocket virtual audio bridge (`/ws` on port 8080) | `voice_engine.c` | **verified on real ESP32-C3**: 16 kHz virtual-mic PCM in, JSON state/transcripts + decoded 24 kHz TTS PCM out; final Edge debug-page run had dropped=0, exact transcript, 97 TTS PCM frames received, no reboots/errors |
| Voicegenie protobuf/WSS client | `voicegenie*.c` | implemented and exercised on device: StartTask/StartSession, batched TaskRequest audio (10,240 B), TextTTS, dynamic RX up to 32 KiB, heartbeats/task/seq fields; wire frames match live SDK captures |
| ESP32 Doubao ASR (voicegenie, request_type=3) | `voice_engine.c` | **verified on device**: 16×640 B PCM batches, interim/final JSON transcript parsing; real C3 returned `你好，这是一次语音合成测试。` through the browser virtual frontend |
| ESP32 Doubao TTS (voicegenie TextTTS request_type=5) + Ogg/Opus decode | `voice_engine.c`, `ogg_opus_decoder.c` | **verified on device**: BidirectionalTTS/EndTTS, per-page streaming Ogg demux, fixed-point libopus 24 kHz mono decode, live PCM returned to browser; low heap observed 37–55 KiB, recovered after each turn |
| I2S audio frontend | `voice_engine.c` | implemented with configurable pins and energy VAD; ESP32-C3 builds with I2S on/off; current board has no I2S hardware attached, so physical INMP441/MAX98357A remains unverified |
| libopus / libogg components | `esp32_idf/components/{opus,ogg}` | libopus 1.3.1 used by runtime decoder; libogg 1.3.5 remains available but runtime uses a small streaming page parser to save ~30 KiB heap on C3 |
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

- Web frontend: binary WebSocket frames; input 16 kHz mono S16LE (browser sends 480 samples / 960 B / 30 ms and flushes the tail on stop; firmware repacks to 320-sample frames and batches 16 frames per TaskRequest); output is decoded 24 kHz mono S16LE PCM from Doubao TextTTS. Text frames carry JSON status/partial/final transcript/assistant/error events. `sdkconfig.defaults` raises lwIP TCP windows to 32 KiB so browser streaming does not stall on the default 5760 B window.
- I2S frontend: same PCM contracts; output routed to I2S DAC/amp instead of WebSocket.

## Notes / constraints

- ESP32-C3 has no PSRAM. ASR WSS, chat HTTPS, and TTS WSS are strictly sequential and each client is destroyed before the next TLS stage. Chat scratch buffers are allocated only during a text turn; a 3 MiB factory partition is used because the default 1 MiB app slot was already 93% full before adding the voice core.
- Real-device verification is documented in `docs/VOICE.md`: Web virtual microphone → C3 ASR → chat → TextTTS → C3 Ogg/Opus decode → `/ws` 24 kHz PCM, including a debug-page run with zero dropped microphone bytes and no reboot. I2S remains an optional compile-time/runtime-triggered frontend for later hardware.
- Doubao TextTTS returns Ogg Opus pages (`OggS`) in protobuf field 8. `ogg_opus_decoder.c` assembles pages/lacing itself and feeds complete Opus packets to libopus. This avoids libogg's eager ~28 KiB stream allocations while remaining RFC 3533 compliant for continuation pages/packets.
- The voice worker owns one turn at a time (`voice_engine.c`): capture → ASR → `app_doubao_chat_collect` → TextTTS decode/playback. The WebSocket frontend and I2S frontend produce/consume the same normalized PCM rates; they are not mixed within one turn.
- Browser audio capture/playback is allowed only as an audio frontend for debug. It must not perform ASR, TTS synthesis, or Opus decoding on behalf of ESP32.

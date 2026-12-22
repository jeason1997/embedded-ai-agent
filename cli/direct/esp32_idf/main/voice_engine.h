#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Voice pipeline + audio frontends.
 *
 *   /ws binary PCM (16 kHz mono S16LE) ─┐
 *   on-board I2S microphone (INMP441)  ─┴─> Doubao ASR
 *      -> text chat -> Doubao TextTTS (Ogg Opus)
 *      -> libogg + libopus decode on ESP32
 *      -> /ws binary PCM (24 kHz mono S16LE) or I2S speaker (MAX98357A)
 */

esp_err_t voice_engine_init(void);

/* Input from the browser debug frontend. */
void voice_engine_web_connected(int fd);
void voice_engine_web_disconnected(int fd);
void voice_engine_web_input(int fd, const uint8_t *pcm, size_t len);
void voice_engine_web_text(int fd, const char *text, size_t len);

/* Push-to-talk from the serial console. */
esp_err_t voice_engine_talk_i2s(void);
void voice_engine_stop(void);
bool voice_engine_i2s_available(void);
bool voice_engine_is_busy(void);

#ifdef __cplusplus
}
#endif

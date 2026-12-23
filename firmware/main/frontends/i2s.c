#include "frontends.h"
#include "runtime.h"
#include "device_config.h"
#include AGENT_BOARD_HEADER

#ifdef AGENT_I2S_OVERRIDE
#undef AUDIO_I2S_ENABLED
#define AUDIO_I2S_ENABLED AGENT_I2S_OVERRIDE
#endif

#if AUDIO_I2S_ENABLED
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include "driver/i2s_std.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "i2s";
enum { MIC_IDLE, MIC_ARMED, MIC_STOP };
static atomic_int mic_state;
enum { FRAME_SAMPLES = AGENT_INPUT_HZ / 50 };

#ifndef I2S_MIC_SPEECH_THRESHOLD
#define I2S_MIC_SPEECH_THRESHOLD 220
#endif
#ifndef I2S_MIC_SILENCE_MS
#define I2S_MIC_SILENCE_MS 900
#endif
#ifndef I2S_MIC_START_TIMEOUT_MS
#define I2S_MIC_START_TIMEOUT_MS 8000
#endif
#ifndef I2S_SPEAKER_VOLUME
#define I2S_SPEAKER_VOLUME 80
#endif

static i2s_chan_handle_t s_i2s_rx;
static i2s_chan_handle_t s_i2s_tx;

static esp_err_t i2s_mic_open(void)
{
    if (s_i2s_rx) {
        return ESP_OK;
    }
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num = 4;
    chan_cfg.dma_frame_num = 160;
    i2s_chan_handle_t rx = NULL;
    esp_err_t err = i2s_new_channel(&chan_cfg, NULL, &rx);
    if (err != ESP_OK) {
        return err;
    }
    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(AGENT_INPUT_HZ),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = (gpio_num_t)I2S_MIC_BCLK_GPIO,
            .ws = (gpio_num_t)I2S_MIC_WS_GPIO,
            .dout = I2S_GPIO_UNUSED,
            .din = (gpio_num_t)I2S_MIC_DIN_GPIO,
        },
    };
    /* INMP441: L/R tied low -> 24-bit data in the left slot, sent as 32-bit samples. */
    std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_LEFT;
    err = i2s_channel_init_std_mode(rx, &std_cfg);
    if (err == ESP_OK) {
        err = i2s_channel_enable(rx);
    }
    if (err != ESP_OK) {
        i2s_del_channel(rx);
        return err;
    }
    s_i2s_rx = rx;
    ESP_LOGI(TAG, "I2S microphone ready: bclk=%d ws=%d din=%d", I2S_MIC_BCLK_GPIO,
             I2S_MIC_WS_GPIO, I2S_MIC_DIN_GPIO);
    return ESP_OK;
}

static void i2s_mic_close(void)
{
    if (!s_i2s_rx) {
        return;
    }
    i2s_channel_disable(s_i2s_rx);
    i2s_del_channel(s_i2s_rx);
    s_i2s_rx = NULL;
}

static esp_err_t i2s_speaker_open(void)
{
    if (s_i2s_tx) {
        return ESP_OK;
    }
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num = 4;
    chan_cfg.dma_frame_num = 240;
    chan_cfg.auto_clear = true; /* Silence while waiting for the next sentence. */
    i2s_chan_handle_t tx = NULL;
    esp_err_t err = i2s_new_channel(&chan_cfg, &tx, NULL);
    if (err != ESP_OK) {
        return err;
    }
    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(AGENT_OUTPUT_HZ),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = (gpio_num_t)I2S_SPK_BCLK_GPIO,
            .ws = (gpio_num_t)I2S_SPK_WS_GPIO,
            .dout = (gpio_num_t)I2S_SPK_DOUT_GPIO,
            .din = I2S_GPIO_UNUSED,
        },
    };
    err = i2s_channel_init_std_mode(tx, &std_cfg);
    if (err == ESP_OK) {
        err = i2s_channel_enable(tx);
    }
    if (err != ESP_OK) {
        i2s_del_channel(tx);
        return err;
    }
    s_i2s_tx = tx;
    ESP_LOGI(TAG, "I2S speaker ready: bclk=%d ws=%d dout=%d", I2S_SPK_BCLK_GPIO,
             I2S_SPK_WS_GPIO, I2S_SPK_DOUT_GPIO);
    return ESP_OK;
}

static void i2s_speaker_close(void)
{
    if (!s_i2s_tx) {
        return;
    }
    /* i2s_channel_write returns when data is queued in DMA, so allow the
     * last descriptors to finish before tearing the channel down. */
    vTaskDelay(pdMS_TO_TICKS(100));
    i2s_channel_disable(s_i2s_tx);
    i2s_del_channel(s_i2s_tx);
    s_i2s_tx = NULL;
}

static int i2s_speaker_write(const int16_t *pcm, size_t samples)
{
    if (!s_i2s_tx) {
        return -1;
    }
    int16_t stereo[240 * 2];
    size_t pos = 0;
    while (pos < samples) {
        size_t n = samples - pos;
        if (n > 240) {
            n = 240;
        }
        for (size_t i = 0; i < n; i++) {
            int32_t v = (int32_t)pcm[pos + i] * I2S_SPEAKER_VOLUME / 100;
            if (v > 32767) {
                v = 32767;
            } else if (v < -32768) {
                v = -32768;
            }
            stereo[i * 2] = (int16_t)v;
            stereo[i * 2 + 1] = (int16_t)v;
        }
        size_t bytes = n * 2 * sizeof(int16_t);
        size_t written = 0;
        esp_err_t err = i2s_channel_write(s_i2s_tx, stereo, bytes, &written, 1000);
        if (err != ESP_OK || written != bytes) {
            ESP_LOGW(TAG, "I2S speaker write failed: %s (%u/%u)", esp_err_to_name(err),
                     (unsigned)written, (unsigned)bytes);
            return -1;
        }
        pos += n;
    }
    return 0;
}

static int rms_level(const int16_t *pcm, size_t samples)
{
    float sum = 0.0f;
    for (size_t i = 0; i < samples; i++) {
        float v = (float)pcm[i];
        sum += v * v;
    }
    return (int)(sqrtf(sum / (float)samples) + 0.5f);
}


static bool capture(agent_pcm_fn sink, void *sink_ctx, void *ctx)
{
    enum { PRE_FRAMES = 4 };
    int32_t *raw = malloc(FRAME_SAMPLES * sizeof(*raw));
    int16_t *ring = malloc(PRE_FRAMES * FRAME_SAMPLES * sizeof(*ring));
    bool ok = false;
    if (!raw || !ring || i2s_mic_open() != ESP_OK) goto close;
    int64_t start = esp_timer_get_time() / 1000;
    bool speaking = false;
    size_t count = 0;
    int silence_ms = 0;
    while (atomic_load(&mic_state) == MIC_ARMED) {
        int64_t elapsed = esp_timer_get_time() / 1000 - start;
        if (elapsed >= AGENT_CAPTURE_MS || (!speaking && elapsed >= I2S_MIC_START_TIMEOUT_MS)) break;
        size_t got = 0;
        esp_err_t err = i2s_channel_read(s_i2s_rx, raw, FRAME_SAMPLES * sizeof(*raw), &got, 100);
        if (err == ESP_ERR_TIMEOUT && got == 0) continue;
        if ((err != ESP_OK && err != ESP_ERR_TIMEOUT) || got < sizeof(*raw)) goto close;
        int16_t *mono = ring + (count % PRE_FRAMES) * FRAME_SAMPLES;
        for (size_t i = 0; i < FRAME_SAMPLES; ++i) {
            mono[i] = i < got / sizeof(*raw) ? (int16_t)(raw[i] >> 16) : 0;
        }
        ++count;
        int level = rms_level(mono, FRAME_SAMPLES);
        if (!speaking) {
            if (level < I2S_MIC_SPEECH_THRESHOLD) continue;
            speaking = true;
            /* Include up to 80 ms before detection to preserve the first syllable. */
            size_t first = count > PRE_FRAMES ? count - PRE_FRAMES : 0;
            for (size_t i = first; i < count; i++) {
                if (!sink(ring + (i % PRE_FRAMES) * FRAME_SAMPLES, FRAME_SAMPLES, sink_ctx)) goto close;
            }
        } else {
            if (!sink(mono, FRAME_SAMPLES, sink_ctx)) goto close;
            silence_ms = level < I2S_MIC_SPEECH_THRESHOLD / 2 ? silence_ms + 20 : 0;
            if (silence_ms >= I2S_MIC_SILENCE_MS) break;
        }
    }
    ok = speaking;
close:
    i2s_mic_close();
    free(raw);
    free(ring);
    return ok;
}

static bool play(const int16_t *pcm, size_t samples, void *ctx)
{
    return i2s_speaker_open() == ESP_OK && i2s_speaker_write(pcm, samples) == 0;
}

static bool local_event(agent_event_t kind, const char *value, void *ctx)
{
    if (kind == AGENT_IDLE) {
        i2s_speaker_close();
        atomic_store(&mic_state, MIC_IDLE);
#if AUDIO_I2S_AUTO_LISTEN
        vTaskDelay(pdMS_TO_TICKS(350));
        (void)i2s_start();
#endif
    }
    return console_event(kind, value, NULL);
}

bool i2s_available(void)
{
    const agent_speech_t *speech = runtime_agent()->speech;
    return agent_has_chat(runtime_agent()) && agent_has_speech(runtime_agent()) &&
           speech->recognize && speech->synthesize;
}

const char *i2s_start(void)
{
    const agent_request_t r = { .action = AGENT_VOICE, .tts = true };
    const agent_frontend_t local = { .event = local_event, .capture = capture, .play = play };
    int expected = MIC_IDLE;
    if (!atomic_compare_exchange_strong(&mic_state, &expected, MIC_ARMED)) return "板载语音正在运行";
    const char *err = runtime_submit(&r, &local);
    if (err) atomic_store(&mic_state, MIC_IDLE);
    return err;
}

void i2s_stop(void)
{
    int expected = MIC_ARMED;
    atomic_compare_exchange_strong(&mic_state, &expected, MIC_STOP);
}

void i2s_autostart(void)
{
#if AUDIO_I2S_AUTO_LISTEN
    if (i2s_available()) (void)i2s_start();
#endif
}
#else
bool i2s_available(void) { return false; }
const char *i2s_start(void) { return "未启用板载 I2S"; }
void i2s_stop(void) {}
void i2s_autostart(void) {}
#endif

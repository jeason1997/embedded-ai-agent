#include "voice_engine.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app_bridge.h"
#include "cJSON.h"
#include "device_config.h"
#include "esp_err.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "ogg_opus_decoder.h"
#include "voicegenie.h"
#include "lwip/sockets.h"

#if AUDIO_I2S_ENABLED
#include "driver/i2s_std.h"
#endif

static const char *TAG = "voice";

#ifndef DOUBAO_TTS_SPEAKER
#define DOUBAO_TTS_SPEAKER "zh_female_taozi_conversation_v4_wvae_bigtts"
#endif
#ifndef DOUBAO_BOT_ID
#define DOUBAO_BOT_ID "7338286299411103781"
#endif
#ifndef AUDIO_I2S_ENABLED
#define AUDIO_I2S_ENABLED 0
#endif
#ifndef AUDIO_I2S_AUTO_LISTEN
#define AUDIO_I2S_AUTO_LISTEN 0
#endif
#ifndef I2S_MIC_BCLK_GPIO
#define I2S_MIC_BCLK_GPIO 4
#endif
#ifndef I2S_MIC_WS_GPIO
#define I2S_MIC_WS_GPIO 5
#endif
#ifndef I2S_MIC_DIN_GPIO
#define I2S_MIC_DIN_GPIO 6
#endif
#ifndef I2S_SPK_BCLK_GPIO
#define I2S_SPK_BCLK_GPIO 7
#endif
#ifndef I2S_SPK_WS_GPIO
#define I2S_SPK_WS_GPIO 10
#endif
#ifndef I2S_SPK_DOUT_GPIO
#define I2S_SPK_DOUT_GPIO 20
#endif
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

#define VOICE_ASR_RATE 16000
#define VOICE_TTS_RATE 12000
#define VOICE_ASR_FRAME_SAMPLES 320 /* 20 ms @ 16 kHz */
#define VOICE_ASR_FRAME_BYTES (VOICE_ASR_FRAME_SAMPLES * 2)
#define VOICE_ASR_UPLINK_FRAMES 16 /* batch 320 ms of audio per TaskRequest */
#define VOICE_ASR_UPLINK_BYTES (VOICE_ASR_FRAME_BYTES * VOICE_ASR_UPLINK_FRAMES)
#define VOICE_ASR_MAX_FRAMES 1250  /* 25 s, matches voice_max_seconds */
#define VOICE_ASR_TEXT_MAX 1024
#define VOICE_TTS_SENTENCE_MAX 180
#define VOICE_TEXT_INPUT_MAX 1800
#define VOICE_PROMPT_MAX (VOICE_ASR_TEXT_MAX + 192)
#define VOICE_WEB_STREAM_SIZE 32768
#define VOICE_TTS_TIMEOUT_MS 90000
#define VOICE_ASR_FINISH_TIMEOUT_MS 20000
#define VOICE_WORKER_STACK 12288

typedef enum {
    SRC_NONE = 0,
    SRC_WEB,
    SRC_I2S,
} voice_source_t;

static SemaphoreHandle_t s_lock;
static SemaphoreHandle_t s_wake;
static TaskHandle_t s_worker;
static StreamBufferHandle_t s_web_stream;
static httpd_handle_t s_httpd;
static int s_ws_fd = -1;
static bool s_busy;
static bool s_capture_open;
static volatile bool s_stop_requested;
static voice_source_t s_source = SRC_NONE;
/* Incoming virtual-mic frames are 30 ms/960 B; 2 KiB also leaves room for
 * JSON control messages from the debug page. */
static uint8_t s_ws_rx[2048];
static uint32_t s_web_dropped_bytes;
static int64_t s_web_drop_warn_ms;
static char s_pending_text[VOICE_TEXT_INPUT_MAX + 1];
static bool s_turn_text;
static bool s_turn_speak;

static int64_t engine_now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static bool stop_requested(void)
{
    return s_stop_requested;
}

static void trim_utf8_tail(char *buf, size_t *len)
{
    size_t n = *len;
    if (!n) {
        return;
    }
    size_t i = n;
    while (i > 0 && ((unsigned char)buf[i - 1] & 0xc0u) == 0x80u) {
        i--;
    }
    if (i == 0) {
        *len = 0;
        buf[0] = '\0';
        return;
    }
    unsigned char lead = (unsigned char)buf[i - 1];
    size_t expected = 1;
    if ((lead & 0xe0u) == 0xc0u) {
        expected = 2;
    } else if ((lead & 0xf0u) == 0xe0u) {
        expected = 3;
    } else if ((lead & 0xf8u) == 0xf0u) {
        expected = 4;
    }
    if (n - (i - 1) < expected) {
        n = i - 1;
        buf[n] = '\0';
        *len = n;
    }
}

static void copy_text(char *dst, size_t dst_cap, const char *src)
{
    if (!dst || !dst_cap) {
        return;
    }
    if (!src) {
        src = "";
    }
    snprintf(dst, dst_cap, "%s", src);
}

static void append_text(char *dst, size_t dst_cap, size_t *dst_len, const char *src)
{
    if (!dst || !dst_cap || !dst_len || !src) {
        return;
    }
    size_t used = *dst_len;
    if (used >= dst_cap - 1) {
        return;
    }
    size_t room = dst_cap - 1 - used;
    size_t add = strlen(src);
    if (add > room) {
        add = room;
    }
    if (add) {
        memcpy(dst + used, src, add);
        used += add;
        dst[used] = '\0';
    }
    *dst_len = used;
}

static void gen_uuid(char out[37])
{
    uint8_t b[16];
    esp_fill_random(b, sizeof(b));
    b[6] = (uint8_t)((b[6] & 0x0f) | 0x40);
    b[8] = (uint8_t)((b[8] & 0x3f) | 0x80);
    snprintf(out, 37,
             "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
             b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
}

static bool cookie_value(const char *name, char *out, size_t out_cap)
{
    const char *cookie = DOUBAO_COOKIE;
    size_t name_len = strlen(name);
    const char *p = cookie;
    while ((p = strstr(p, name)) != NULL) {
        bool boundary = (p == cookie || p[-1] == ';' || isspace((unsigned char)p[-1]));
        if (boundary && p[name_len] == '=') {
            p += name_len + 1;
            size_t n = 0;
            while (*p && *p != ';' && !isspace((unsigned char)*p)) {
                if (n + 1 < out_cap) {
                    out[n++] = *p;
                }
                p++;
            }
            out[n] = '\0';
            return n > 0;
        }
        p += name_len;
    }
    out[0] = '\0';
    return false;
}

static bool get_uid(char *out, size_t out_cap)
{
#ifdef DOUBAO_UID
    if (sizeof(DOUBAO_UID) > 1 && DOUBAO_UID[0] != '\0') {
        snprintf(out, out_cap, "%s", DOUBAO_UID);
        return out[0] != '\0';
    }
#endif
    if (!cookie_value("__tea__ug__uid", out, out_cap)) {
        return false;
    }
    for (const char *p = out; *p; p++) {
        if (!isdigit((unsigned char)*p)) {
            out[0] = '\0';
            return false;
        }
    }
    return true;
}

/* -------------------------------------------------------------------------- */
/* WebSocket debug frontend and status notifications                          */
/* -------------------------------------------------------------------------- */

static void ws_send_json(cJSON *root)
{
    if (!root || s_ws_fd < 0 || !s_httpd) {
        cJSON_Delete(root);
        return;
    }
    char *payload = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!payload) {
        return;
    }
    httpd_ws_frame_t frame;
    memset(&frame, 0, sizeof(frame));
    frame.final = true;
    frame.type = HTTPD_WS_TYPE_TEXT;
    frame.payload = (uint8_t *)payload;
    frame.len = strlen(payload);
    esp_err_t err = httpd_ws_send_frame_async(s_httpd, s_ws_fd, &frame);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "web status send failed: %s", esp_err_to_name(err));
    }
    free(payload);
}

static void notify_state(voice_source_t source, const char *state, const char *message)
{
    if (source != SRC_WEB) {
        return;
    }
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return;
    }
    cJSON_AddStringToObject(root, "type", "state");
    cJSON_AddStringToObject(root, "state", state ? state : "idle");
    if (message) {
        cJSON_AddStringToObject(root, "message", message);
    }
    ws_send_json(root);
}

static void notify_text(voice_source_t source, const char *type, const char *text)
{
    if (source != SRC_WEB || !text) {
        return;
    }
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return;
    }
    cJSON_AddStringToObject(root, "type", type);
    cJSON_AddStringToObject(root, "text", text);
    ws_send_json(root);
}

static void notify_error(voice_source_t source, const char *message)
{
    if (source != SRC_WEB) {
        return;
    }
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return;
    }
    cJSON_AddStringToObject(root, "type", "error");
    cJSON_AddStringToObject(root, "message", message ? message : "voice error");
    ws_send_json(root);
}

static void notify_assistant(voice_source_t source, const char *text, const char *conversation_id)
{
    if (source != SRC_WEB) return;
    cJSON *root = cJSON_CreateObject();
    if (!root) return;
    cJSON_AddStringToObject(root, "type", "assistant");
    if (text && text[0]) cJSON_AddStringToObject(root, "text", text);
    if (conversation_id && conversation_id[0]) {
        cJSON_AddStringToObject(root, "conversation_id", conversation_id);
    }
    ws_send_json(root);
}

static void notify_delta(voice_source_t source, const char *text)
{
    if (source == SRC_WEB && text && text[0]) notify_text(source, "delta", text);
}

extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[] asm("_binary_index_html_end");

/* Main web UI is served by the ESP32 itself. The browser talks only to this
 * device's /ws; no PC Python backend is involved in text chat or TTS. */
static esp_err_t index_page_handler(httpd_req_t *req)
{
    size_t len = (size_t)(index_html_end - index_html_start);
    if (len && index_html_start[len - 1] == '\0') len--;
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, index_html_start, (ssize_t)len);
}

static esp_err_t audio_ws_handler(httpd_req_t *req)
{
    int fd = httpd_req_to_sockfd(req);
    if (req->method == HTTP_GET) {
        voice_engine_web_connected(fd);
        return ESP_OK;
    }

    httpd_ws_frame_t pkt;
    memset(&pkt, 0, sizeof(pkt));
    esp_err_t ret = httpd_ws_recv_frame(req, &pkt, 0);
    if (ret != ESP_OK) {
        return ret;
    }
    if (pkt.len > sizeof(s_ws_rx)) {
        ESP_LOGW(TAG, "oversized web frame dropped (%u bytes)", (unsigned)pkt.len);
        return ESP_ERR_INVALID_SIZE;
    }
    if (pkt.len) {
        pkt.payload = s_ws_rx;
        ret = httpd_ws_recv_frame(req, &pkt, pkt.len);
        if (ret != ESP_OK) {
            return ret;
        }
    }
    if (pkt.type == HTTPD_WS_TYPE_BINARY) {
        voice_engine_web_input(fd, s_ws_rx, pkt.len);
    } else if (pkt.type == HTTPD_WS_TYPE_TEXT) {
        voice_engine_web_text(fd, (const char *)s_ws_rx, pkt.len);
    } else if (pkt.type == HTTPD_WS_TYPE_CLOSE) {
        voice_engine_web_disconnected(fd);
    }
    return ESP_OK;
}

static esp_err_t start_audio_http(void)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = 8080;
    cfg.stack_size = 8192;
    cfg.lru_purge_enable = true;
    cfg.max_open_sockets = 4;
    cfg.uri_match_fn = httpd_uri_match_wildcard;
    esp_err_t err = httpd_start(&s_httpd, &cfg);
    if (err != ESP_OK) {
        s_httpd = NULL;
        return err;
    }
    httpd_uri_t uri;
    memset(&uri, 0, sizeof(uri));
    uri.uri = "/ws";
    uri.method = HTTP_GET;
    uri.handler = audio_ws_handler;
    uri.is_websocket = true;
    uri.handle_ws_control_frames = true;
    err = httpd_register_uri_handler(s_httpd, &uri);
    if (err != ESP_OK) {
        httpd_stop(s_httpd);
        s_httpd = NULL;
        return err;
    }
    httpd_uri_t root;
    memset(&root, 0, sizeof(root));
    root.uri = "/";
    root.method = HTTP_GET;
    root.handler = index_page_handler;
    err = httpd_register_uri_handler(s_httpd, &root);
    if (err == ESP_OK) {
        httpd_uri_t page = root;
        page.uri = "/index.html";
        err = httpd_register_uri_handler(s_httpd, &page);
    }
    if (err != ESP_OK) {
        httpd_stop(s_httpd);
        s_httpd = NULL;
    }
    return err;
}

static bool start_turn_locked(voice_source_t source)
{
    if (s_busy) {
        return false;
    }
    s_busy = true;
    s_source = source;
    s_turn_text = false;
    s_turn_speak = false;
    s_capture_open = true;
    s_stop_requested = false;
    if (source == SRC_WEB && s_web_stream) {
        xStreamBufferReset(s_web_stream);
        s_web_dropped_bytes = 0;
        s_web_drop_warn_ms = 0;
    }
    xSemaphoreGive(s_wake);
    return true;
}

static bool start_text_turn_locked(const char *text)
{
    if (s_busy || !text || !text[0]) return false;
    snprintf(s_pending_text, sizeof(s_pending_text), "%s", text);
    s_busy = true;
    s_source = SRC_WEB;
    s_turn_text = true;
    s_turn_speak = false;
    s_capture_open = false;
    s_stop_requested = false;
    xSemaphoreGive(s_wake);
    return true;
}

static bool start_speak_turn_locked(const char *text)
{
    if (s_busy || !text || !text[0]) return false;
    snprintf(s_pending_text, sizeof(s_pending_text), "%s", text);
    s_busy = true;
    s_source = SRC_WEB;
    s_turn_text = false;
    s_turn_speak = true;
    s_capture_open = false;
    s_stop_requested = false;
    xSemaphoreGive(s_wake);
    return true;
}

void voice_engine_web_connected(int fd)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int nodelay = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
    /* A late/reconnected tab must not steal notifications from an active turn. */
    if (s_ws_fd < 0 || !s_busy) {
        s_ws_fd = fd;
    }
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "web audio client connected fd=%d", fd);
}

void voice_engine_web_disconnected(int fd)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_ws_fd == fd) {
        s_ws_fd = -1;
    }
    if (s_source == SRC_WEB) {
        s_stop_requested = true;
        s_capture_open = false;
    }
    xSemaphoreGive(s_lock);
}

void voice_engine_web_input(int fd, const uint8_t *pcm, size_t len)
{
    if (!s_lock || !pcm || !len) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_ws_fd != fd) {
        xSemaphoreGive(s_lock);
        return;
    }
    if (!s_busy && s_source == SRC_NONE) {
        (void)start_turn_locked(SRC_WEB);
    }
    if (s_source == SRC_WEB && s_capture_open && !s_stop_requested) {
        size_t sent = xStreamBufferSend(s_web_stream, pcm, len, 0);
        if (sent < len) {
            s_web_dropped_bytes += (uint32_t)(len - sent);
            int64_t now = engine_now_ms();
            if (now - s_web_drop_warn_ms >= 500) {
                s_web_drop_warn_ms = now;
                ESP_LOGW(TAG, "web mic buffer full, dropped %u bytes total",
                         (unsigned)s_web_dropped_bytes);
            }
        }
    }
    xSemaphoreGive(s_lock);
}

void voice_engine_web_text(int fd, const char *text, size_t len)
{
    if (!text || !len) {
        return;
    }
    cJSON *root = cJSON_ParseWithLength(text, len);
    bool stop = false;
    bool start = false;
    bool new_chat = false;
    bool text_request = false;
    bool speak_request = false;
    bool has_cid = false;
    char requested_cid[32] = "";
    char request_text[VOICE_TEXT_INPUT_MAX + 1] = "";
    if (root) {
        const char *type = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "type"));
        if (type && strcmp(type, "stop") == 0) {
            stop = true;
        } else if (type && strcmp(type, "start") == 0) {
            start = true;
            cJSON *jcid = cJSON_GetObjectItemCaseSensitive(root, "conversation_id");
            if (cJSON_IsString(jcid) && jcid->valuestring) {
                has_cid = true;
                copy_text(requested_cid, sizeof(requested_cid), jcid->valuestring);
            }
        } else if (type && strcmp(type, "text") == 0) {
            cJSON *jtext = cJSON_GetObjectItemCaseSensitive(root, "text");
            if (cJSON_IsString(jtext) && jtext->valuestring) {
                copy_text(request_text, sizeof(request_text), jtext->valuestring);
                text_request = true;
            }
            cJSON *jcid = cJSON_GetObjectItemCaseSensitive(root, "conversation_id");
            if (cJSON_IsString(jcid) && jcid->valuestring) {
                has_cid = true;
                copy_text(requested_cid, sizeof(requested_cid), jcid->valuestring);
            }
        } else if (type && strcmp(type, "speak") == 0) {
            cJSON *jtext = cJSON_GetObjectItemCaseSensitive(root, "text");
            if (cJSON_IsString(jtext) && jtext->valuestring) {
                copy_text(request_text, sizeof(request_text), jtext->valuestring);
                speak_request = true;
            }
        } else if (type && strcmp(type, "new") == 0) {
            new_chat = true;
        }
        cJSON_Delete(root);
    } else if (len >= 4 && strncmp(text, "stop", 4) == 0) {
        stop = true;
    }
    if (stop) {
        ESP_LOGI(TAG, "web client requested stop fd=%d", fd);
        voice_engine_stop();
    } else if (start && s_lock) {
        /*
         * The debug page asks the firmware to connect and establish the ASR
         * session first; it starts sending microphone PCM only after the
         * "listening" state arrives. This avoids overflowing the small C3
         * stream buffer while the TLS/WebSocket handshake is in progress.
         */
        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool started = false;
        if (!s_busy && s_source == SRC_NONE) {
            s_ws_fd = fd;
            started = start_turn_locked(SRC_WEB);
        }
        xSemaphoreGive(s_lock);
        if (started) {
            ESP_LOGI(TAG, "web client requested start fd=%d", fd);
            if (has_cid) {
                app_doubao_set_conversation_id(requested_cid);
            }
        } else {
            notify_error(SRC_WEB, "语音通道正忙，请稍后重试");
            notify_state(SRC_WEB, "idle", "就绪");
        }
    } else if (text_request && s_lock) {
        if (fd != s_ws_fd) {
            s_ws_fd = fd;
        }
        if (has_cid) {
            app_doubao_set_conversation_id(requested_cid);
        }
        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool started = start_text_turn_locked(request_text);
        xSemaphoreGive(s_lock);
        if (started) {
            ESP_LOGI(TAG, "web text request fd=%d (%u bytes)", fd, (unsigned)strlen(request_text));
        } else {
            notify_error(SRC_WEB, "ESP32 正在处理上一轮请求，请稍后再发");
            notify_state(SRC_WEB, "idle", "就绪");
        }
    } else if (speak_request && s_lock) {
        if (fd != s_ws_fd) {
            s_ws_fd = fd;
        }
        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool started = start_speak_turn_locked(request_text);
        xSemaphoreGive(s_lock);
        if (started) {
            ESP_LOGI(TAG, "web speak request fd=%d (%u bytes)", fd, (unsigned)strlen(request_text));
        } else {
            notify_error(SRC_WEB, "ESP32 正在处理上一轮请求，请稍后再朗读");
            notify_state(SRC_WEB, "idle", "就绪");
        }
    } else if (new_chat && s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool idle = !s_busy && s_source == SRC_NONE;
        xSemaphoreGive(s_lock);
        if (idle) {
            app_doubao_set_conversation_id("");
            ESP_LOGI(TAG, "web client started a new ESP32 conversation");
        }
    }
}

/* -------------------------------------------------------------------------- */
/* I2S microphone and speaker (compiled out when AUDIO_I2S_ENABLED == 0)      */
/* -------------------------------------------------------------------------- */

#if AUDIO_I2S_ENABLED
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
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(VOICE_ASR_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = (gpio_num_t)I2S_MIC_BCLK_GPIO,
            .ws = (gpio_num_t)I2S_MIC_WS_GPIO,
            .dout = I2S_GPIO_UNUSED,
            .din = (gpio_num_t)I2S_MIC_DIN_GPIO,
        },
    };
#if CONFIG_IDF_TARGET_ESP32C3 || CONFIG_IDF_TARGET_ESP32S3
    /* INMP441: L/R tied low -> 24-bit data in the left slot, sent as 32-bit samples. */
    std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_LEFT;
#endif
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
    i2s_chan_handle_t tx = NULL;
    esp_err_t err = i2s_new_channel(&chan_cfg, &tx, NULL);
    if (err != ESP_OK) {
        return err;
    }
    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(VOICE_TTS_RATE),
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

#else /* !AUDIO_I2S_ENABLED */

bool voice_engine_i2s_available(void)
{
    return false;
}

esp_err_t voice_engine_talk_i2s(void)
{
    return ESP_ERR_NOT_SUPPORTED;
}

#endif /* AUDIO_I2S_ENABLED */

/* -------------------------------------------------------------------------- */
/* Doubao ASR over voicegenie WSS                                             */
/* -------------------------------------------------------------------------- */

static bool is_protocol_failure(const vg_wire_message_t *msg)
{
    return strcmp(msg->event, "SessionFailed") == 0 ||
           strcmp(msg->event, "TaskFailed") == 0 ||
           strcmp(msg->event, "SessionClosed") == 0 ||
           strcmp(msg->event, "TTSException") == 0 ||
           strcmp(msg->event, "TTSError") == 0 ||
           strcmp(msg->event, "SessionCanceled") == 0;
}

static esp_err_t vg_connect_with_retry(voicegenie_client_t *client,
                                       const voicegenie_connect_params_t *params,
                                       int timeout_ms)
{
    esp_err_t err = ESP_FAIL;
    for (int attempt = 0; attempt < 2; attempt++) {
        err = vg_connect(client, params, timeout_ms);
        if (err == ESP_OK) {
            return ESP_OK;
        }
        if (attempt == 0) {
            ESP_LOGW(TAG, "voicegenie connect attempt 1 failed (%s), retrying", esp_err_to_name(err));
            vTaskDelay(pdMS_TO_TICKS(600));
        }
    }
    return err;
}

static int build_asr_session_json(char *buf, size_t cap)
{
    char uid[32];
    if (!get_uid(uid, sizeof(uid))) {
        ESP_LOGE(TAG, "DOUBAO_COOKIE has no __tea__ug__uid; export a full Cookie header");
        return -1;
    }
    char msg_uuid[37];
    gen_uuid(msg_uuid);
    uint64_t r = ((uint64_t)esp_random() << 32) | (uint64_t)esp_random();
    unsigned long long conv_suffix = (unsigned long long)(r % 10000000000000000ULL);
    const char *did = DOUBAO_DEVICE_ID;
    int n = snprintf(
        buf, cap,
        "{\"business\":1,\"enable_audio_input\":true,\"query_mode\":2,\"interrupt_type\":0,\"request_type\":3,"
        "\"chat\":{\"bot_id\":\"%s\",\"message_id\":\"\",\"uid\":\"%s\",\"conversation_id\":\"local_%llu\","
        "\"new_conversation\":false,\"question_id\":\"\",\"local_message_id\":\"%s\"},"
        "\"asr\":{\"audio_info\":{\"channel\":1,\"format\":\"pcm\",\"sample_rate\":16000},"
        "\"lang\":\"zh\",\"model\":\"bigasr-acllm-release-grpc-main\",\"enable_vad\":true,"
        "\"enable_punctuation\":true,\"enable_itn\":true,\"enable_disfluency\":true,"
        "\"enable_text_post_process\":true,\"asr_text_post_process_type\":\"last_post_process\","
        "\"enable_asr_twopass\":true,\"force_finish\":false,"
        "\"extra\":{\"use_bigasr_audio_emb\":true,\"enable_shot_audio_without_vad\":true,"
        "\"enable_asr_twopass\":true,\"local_message_id\":\"%s\",\"asr_context\":\"{}\","
        "\"force_to_speech_ms\":10000,\"voice_max_seconds\":25,\"end_smooth_window_ms\":800,"
        "\"enable_text_format\":true}},"
        "\"tts\":{\"audio_config\":null,\"extra\":null},"
        "\"extra\":{\"task_mode\":\"chat\",\"did\":\"%s\",\"app_version\":20800,\"uid\":\"%s\","
        "\"enable_text_simple_report\":true,\"enable_section_report\":true,"
        "\"enable_card_simple_report\":true,\"enable_image_asr_ctx\":true,"
        "\"disable_markdown_filter\":true,\"enable_asr_audio_context\":false,"
        "\"is_server_error_retry\":false}}",
        DOUBAO_BOT_ID, uid, conv_suffix, msg_uuid, msg_uuid, did, uid);
    if (n < 0 || (size_t)n >= cap) {
        return -1;
    }
    return n;
}

typedef struct {
    char *final_text;
    size_t final_cap;
    size_t final_len;
    char last_interim[VOICE_ASR_TEXT_MAX];
    bool any_response;
    voice_source_t source;
} asr_result_t;

static void handle_asr_response(const vg_wire_message_t *msg, asr_result_t *res)
{
    if (!msg->payload || !msg->payload_len) {
        return;
    }
    cJSON *root = cJSON_ParseWithLength((const char *)msg->payload, msg->payload_len);
    if (!root) {
        return;
    }
    cJSON *results = cJSON_GetObjectItemCaseSensitive(root, "results");
    cJSON *first = cJSON_GetArrayItem(results, 0);
    cJSON *jtext = cJSON_GetObjectItemCaseSensitive(first, "text");
    if (!cJSON_IsString(jtext) || !jtext->valuestring || !jtext->valuestring[0]) {
        cJSON_Delete(root);
        return;
    }
    bool is_final = false;
    cJSON *ji = cJSON_GetObjectItemCaseSensitive(first, "is_interim");
    cJSON *jf = cJSON_GetObjectItemCaseSensitive(first, "is_final");
    if (cJSON_IsBool(ji)) {
        is_final = !cJSON_IsTrue(ji);
    } else if (cJSON_IsBool(jf)) {
        is_final = cJSON_IsTrue(jf);
    }
    res->any_response = true;
    if (is_final) {
        if (res->final_len && res->final_len < res->final_cap - 1) {
            /* Keep punctuation/segments intact when a long utterance is split
             * into multiple final events. */
        }
        append_text(res->final_text, res->final_cap, &res->final_len, jtext->valuestring);
        trim_utf8_tail(res->final_text, &res->final_len);
        res->last_interim[0] = '\0';
        notify_text(res->source, "transcript", jtext->valuestring);
    } else {
        copy_text(res->last_interim, sizeof(res->last_interim), jtext->valuestring);
        notify_text(res->source, "partial", jtext->valuestring);
    }
    cJSON_Delete(root);
}

static bool poll_asr_nonblocking(voicegenie_client_t *client, asr_result_t *res, bool *protocol_failed)
{
    vg_wire_message_t msg;
    while (vg_poll(client, 0, &msg) == ESP_OK) {
        if (strcmp(msg.event, "ASRResponse") == 0) {
            if (msg.status_code != 0 && msg.status_code != VG_STATUS_OK) {
                *protocol_failed = true;
                return false;
            }
            handle_asr_response(&msg, res);
        } else if (strcmp(msg.event, "ASREnded") == 0) {
            /* Normally drained by the post-EndASR loop. */
        } else if (is_protocol_failure(&msg)) {
            ESP_LOGE(TAG, "ASR %s: code=%ld text=%s", msg.event, (long)msg.status_code, msg.status_text);
            *protocol_failed = true;
            return false;
        }
    }
    return !*protocol_failed;
}

static bool capture_web_audio(voicegenie_client_t *client, asr_result_t *res, bool *protocol_failed)
{
    /*
     * The browser sends 30 ms 960-byte PCM frames. We regroup them into
     * sixteen 20 ms frames (10240 B) per TaskRequest. Sending one small TLS
     * record per 20 ms could not keep up with real-time 32 KiB/s on the C3;
     * live voicegenie probes with 2560/5120/6400/7680/10240-byte batches all
     * returned the same transcript.
     */
    uint8_t *pending = malloc(VOICE_ASR_UPLINK_BYTES);
    if (!pending) {
        *protocol_failed = true;
        return false;
    }
    size_t have = 0;
    size_t chunks_sent = 0;
    size_t frames_sent = 0;
    int64_t started = engine_now_ms();
    int64_t last_rx = started;

    for (;;) {
        if (stop_requested() || *protocol_failed) {
            break;
        }
        int64_t now = engine_now_ms();
        if (now - started >= (int64_t)VOICE_ASR_MAX_FRAMES * 20) {
            break;
        }
        size_t want = VOICE_ASR_UPLINK_BYTES - have;
        size_t got = xStreamBufferReceive(s_web_stream, pending + have, want, pdMS_TO_TICKS(50));
        now = engine_now_ms();
        if (got) {
            have += got;
            last_rx = now;
        }
        if (have == VOICE_ASR_UPLINK_BYTES) {
            if (vg_send_task_request(client, pending, VOICE_ASR_UPLINK_BYTES) != ESP_OK) {
                *protocol_failed = true;
                break;
            }
            chunks_sent++;
            frames_sent += VOICE_ASR_UPLINK_FRAMES;
            have = 0;
            (void)poll_asr_nonblocking(client, res, protocol_failed);
        }
        now = engine_now_ms();
        if (chunks_sent > 0 && now - last_rx >= 1500) {
            break;
        }
        if (chunks_sent == 0 && now - last_rx >= 3000) {
            break;
        }
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_capture_open = false;
    xSemaphoreGive(s_lock);

    if (have > 0 && !*protocol_failed) {
        memset(pending + have, 0, VOICE_ASR_UPLINK_BYTES - have);
        if (vg_send_task_request(client, pending, VOICE_ASR_UPLINK_BYTES) == ESP_OK) {
            chunks_sent++;
            frames_sent += (have + VOICE_ASR_FRAME_BYTES - 1) / VOICE_ASR_FRAME_BYTES;
        } else {
            *protocol_failed = true;
        }
    }
    ESP_LOGI(TAG, "web capture finished: frames=%u chunks=%u dropped=%u bytes",
             (unsigned)frames_sent, (unsigned)chunks_sent, (unsigned)s_web_dropped_bytes);
    bool captured = chunks_sent > 0;
    free(pending);
    return captured;
}

#if AUDIO_I2S_ENABLED
static int rms_level(const int16_t *pcm, size_t samples)
{
    float sum = 0.0f;
    for (size_t i = 0; i < samples; i++) {
        float v = (float)pcm[i];
        sum += v * v;
    }
    return (int)(sqrtf(sum / (float)samples) + 0.5f);
}

static bool capture_i2s_audio(voicegenie_client_t *client, asr_result_t *res, bool *protocol_failed)
{
    enum { PRE_FRAMES = 4 };
    int32_t *raw = heap_caps_malloc(VOICE_ASR_FRAME_SAMPLES * sizeof(int32_t), MALLOC_CAP_8BIT);
    int16_t *mono = heap_caps_malloc(VOICE_ASR_FRAME_SAMPLES * sizeof(int16_t), MALLOC_CAP_8BIT);
    int16_t *pre = calloc(PRE_FRAMES * VOICE_ASR_FRAME_SAMPLES, sizeof(int16_t));
    uint8_t *uplink = malloc(VOICE_ASR_UPLINK_BYTES);
    if (!raw || !mono || !pre || !uplink) {
        free(raw);
        free(mono);
        free(pre);
        free(uplink);
        ESP_LOGE(TAG, "no memory for microphone buffers");
        return false;
    }
    esp_err_t err = i2s_mic_open();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "I2S microphone open failed: %s", esp_err_to_name(err));
        free(raw);
        free(mono);
        free(pre);
        free(uplink);
        return false;
    }

    int64_t started = engine_now_ms();
    bool speech_started = false;
    size_t pre_count = 0;
    size_t pre_next = 0;
    size_t frames_sent = 0;
    size_t chunks_sent = 0;
    size_t uplink_fill = 0;
    int silence_frames = 0;
    const int silence_limit = I2S_MIC_SILENCE_MS / 20;

    for (;;) {
        if (stop_requested() || *protocol_failed) {
            break;
        }
        size_t got = 0;
        err = i2s_channel_read(s_i2s_rx, raw, VOICE_ASR_FRAME_SAMPLES * sizeof(int32_t), &got, 100);
        if (err != ESP_OK || got < sizeof(int32_t)) {
            if (err == ESP_ERR_TIMEOUT) {
                continue;
            }
            ESP_LOGW(TAG, "I2S microphone read failed: %s (%u)", esp_err_to_name(err), (unsigned)got);
            break;
        }
        size_t samples = got / sizeof(int32_t);
        if (samples > VOICE_ASR_FRAME_SAMPLES) {
            samples = VOICE_ASR_FRAME_SAMPLES;
        }
        for (size_t i = 0; i < VOICE_ASR_FRAME_SAMPLES; i++) {
            int32_t s = i < samples ? (raw[i] >> 16) : 0; /* INMP441: top 16 bits */
            if (s > 32767) {
                s = 32767;
            } else if (s < -32768) {
                s = -32768;
            }
            mono[i] = (int16_t)s;
        }
        int level = rms_level(mono, VOICE_ASR_FRAME_SAMPLES);
        int64_t now = engine_now_ms();

        if (!speech_started) {
            int16_t *slot = pre + pre_next * VOICE_ASR_FRAME_SAMPLES;
            memcpy(slot, mono, VOICE_ASR_FRAME_SAMPLES * sizeof(int16_t));
            pre_next = (pre_next + 1) % PRE_FRAMES;
            if (pre_count < PRE_FRAMES) {
                pre_count++;
            }
            if (level >= I2S_MIC_SPEECH_THRESHOLD) {
                speech_started = true;
                ESP_LOGI(TAG, "speech detected (rms=%d), streaming to Doubao", level);
                size_t first = (pre_next + PRE_FRAMES - pre_count) % PRE_FRAMES;
                for (size_t k = 0; k < pre_count; k++) {
                    int16_t *pf = pre + ((first + k) % PRE_FRAMES) * VOICE_ASR_FRAME_SAMPLES;
                    memcpy(uplink + k * VOICE_ASR_FRAME_BYTES, pf, VOICE_ASR_FRAME_BYTES);
                }
                uplink_fill = pre_count * VOICE_ASR_FRAME_BYTES;
                frames_sent += pre_count;
                if (uplink_fill == VOICE_ASR_UPLINK_BYTES) {
                    if (vg_send_task_request(client, uplink, VOICE_ASR_UPLINK_BYTES) != ESP_OK) {
                        *protocol_failed = true;
                    } else {
                        chunks_sent++;
                        uplink_fill = 0;
                        (void)poll_asr_nonblocking(client, res, protocol_failed);
                    }
                }
            } else if (now - started >= I2S_MIC_START_TIMEOUT_MS) {
                ESP_LOGW(TAG, "no speech detected within %d ms (rms=%d)", I2S_MIC_START_TIMEOUT_MS, level);
                break;
            }
            continue;
        }

        memcpy(uplink + uplink_fill, mono, VOICE_ASR_FRAME_BYTES);
        uplink_fill += VOICE_ASR_FRAME_BYTES;
        frames_sent++;
        if (level >= I2S_MIC_SPEECH_THRESHOLD / 2) {
            silence_frames = 0;
        } else {
            silence_frames++;
        }
        if (uplink_fill == VOICE_ASR_UPLINK_BYTES) {
            if (vg_send_task_request(client, uplink, VOICE_ASR_UPLINK_BYTES) != ESP_OK) {
                *protocol_failed = true;
                break;
            }
            chunks_sent++;
            uplink_fill = 0;
            (void)poll_asr_nonblocking(client, res, protocol_failed);
        }
        if (silence_frames >= silence_limit) {
            ESP_LOGI(TAG, "end of speech detected after %d ms silence", silence_frames * 20);
            break;
        }
        if (frames_sent >= VOICE_ASR_MAX_FRAMES) {
            break;
        }
    }

    if (uplink_fill > 0 && !*protocol_failed) {
        memset(uplink + uplink_fill, 0, VOICE_ASR_UPLINK_BYTES - uplink_fill);
        if (vg_send_task_request(client, uplink, VOICE_ASR_UPLINK_BYTES) == ESP_OK) {
            chunks_sent++;
        } else {
            *protocol_failed = true;
        }
    }
    i2s_mic_close();
    free(raw);
    free(mono);
    free(pre);
    free(uplink);
    ESP_LOGI(TAG, "I2S capture finished: frames=%u chunks=%u",
             (unsigned)frames_sent, (unsigned)chunks_sent);
    return chunks_sent > 0;
}
#else
static bool capture_i2s_audio(voicegenie_client_t *client, asr_result_t *res, bool *protocol_failed)
{
    (void)client;
    (void)res;
    (void)protocol_failed;
    return false;
}
#endif

static bool run_asr(voice_source_t source, char *transcript, size_t transcript_cap)
{
    voice_source_t notify_source = source;
    transcript[0] = '\0';
    char uid_check[32];
    if (!get_uid(uid_check, sizeof(uid_check))) {
        notify_error(notify_source, "Cookie 缺少 __tea__ug__uid，无法发起语音识别");
        return false;
    }

    voicegenie_client_t *client = vg_client_create();
    if (!client) {
        notify_error(notify_source, "内存不足，无法创建语音客户端");
        return false;
    }
    voicegenie_connect_params_t params = {
        .cookie = DOUBAO_COOKIE,
        .user_agent = DOUBAO_USER_AGENT,
        .web_id = DOUBAO_WEB_ID,
        .tea_uuid = DOUBAO_TEA_UUID,
        .web_tab_id = DOUBAO_WEB_TAB_ID,
    };
    char *session_json = malloc(2048);
    if (!session_json) {
        vg_client_destroy(client);
        notify_error(notify_source, "内存不足");
        return false;
    }
    int session_len = build_asr_session_json(session_json, 2048);
    if (session_len < 0) {
        free(session_json);
        vg_client_destroy(client);
        notify_error(notify_source, "构造 ASR 会话失败，请检查 device_config.h 的 UID/Cookie");
        return false;
    }
    ESP_LOGI(TAG, "ASR session payload %d bytes", session_len);

    esp_err_t err = vg_connect_with_retry(client, &params, 15000);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "voicegenie ASR connect failed: %s", esp_err_to_name(err));
        notify_error(notify_source, "连接豆包 ASR 失败");
        free(session_json);
        vg_client_destroy(client);
        return false;
    }
    notify_state(notify_source, "listening", "正在聆听…");
    err = vg_start_session(client, session_json, 15000);
    free(session_json);
    if (err != ESP_OK) {
        notify_error(notify_source, "豆包 ASR 会话启动失败");
        vg_client_destroy(client);
        return false;
    }

    asr_result_t res;
    memset(&res, 0, sizeof(res));
    res.final_text = transcript;
    res.final_cap = transcript_cap;
    res.source = source;
    bool protocol_failed = false;
    bool captured = false;
    if (source == SRC_WEB) {
        captured = capture_web_audio(client, &res, &protocol_failed);
    } else {
        captured = capture_i2s_audio(client, &res, &protocol_failed);
    }

    bool ended = false;
    if (captured && !protocol_failed) {
        err = vg_send_event(client, "EndASR", "{}");
        if (err == ESP_OK) {
            int64_t deadline = engine_now_ms() + VOICE_ASR_FINISH_TIMEOUT_MS;
            while (engine_now_ms() < deadline) {
                vg_wire_message_t msg;
                err = vg_poll(client, 500, &msg);
                if (err == ESP_ERR_TIMEOUT) {
                    continue;
                }
                if (err != ESP_OK) {
                    break;
                }
                if (strcmp(msg.event, "ASRResponse") == 0) {
                    if (msg.status_code != 0 && msg.status_code != VG_STATUS_OK) {
                        protocol_failed = true;
                        break;
                    }
                    handle_asr_response(&msg, &res);
                } else if (strcmp(msg.event, "ASREnded") == 0) {
                    ended = true;
                    break;
                } else if (is_protocol_failure(&msg)) {
                    ESP_LOGE(TAG, "ASR %s: code=%ld text=%s", msg.event, (long)msg.status_code, msg.status_text);
                    protocol_failed = true;
                    break;
                }
            }
        }
    }

    if (ended && res.final_len == 0 && res.last_interim[0]) {
        copy_text(transcript, transcript_cap, res.last_interim);
        res.final_len = strlen(transcript);
    }
    if (res.final_len > 0) {
        trim_utf8_tail(transcript, &res.final_len);
    }
    if (ended) {
        (void)vg_send_event(client, "FinishSession", "{}");
    } else {
        (void)vg_send_event(client, "CancelSession", "{}");
    }
    vg_client_destroy(client);

    if (!captured || protocol_failed || !ended || transcript[0] == '\0') {
        if (!captured) {
            notify_error(notify_source, source == SRC_I2S ? "未检测到语音，请靠近麦克风重试" : "没有收到麦克风音频");
        } else if (!ended) {
            notify_error(notify_source, "豆包语音识别超时");
        } else if (transcript[0] == '\0') {
            notify_error(notify_source, "没有识别到清晰语音");
        } else {
            notify_error(notify_source, "豆包语音识别失败");
        }
        return false;
    }
    notify_text(notify_source, "transcript", transcript);
    ESP_LOGI(TAG, "ASR result (%u bytes): %s", (unsigned)strlen(transcript), transcript);
    return true;
}

/* -------------------------------------------------------------------------- */
/* Doubao TextTTS -> Ogg/Opus decode -> frontend                              */
/* -------------------------------------------------------------------------- */

static int json_escape_text(const char *in, char *out, size_t out_cap)
{
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p; p++) {
        unsigned c = *p;
        const char *esc = NULL;
        size_t esc_len = 0;
        if (c == '"' || c == '\\') {
            esc = (c == '"') ? "\\\"" : "\\\\";
            esc_len = 2;
        } else if (c == '\n') {
            esc = "\\n";
            esc_len = 2;
        } else if (c == '\r') {
            esc = "\\r";
            esc_len = 2;
        } else if (c == '\t') {
            esc = "\\t";
            esc_len = 2;
        }
        if (esc) {
            if (o + esc_len >= out_cap) {
                return -1;
            }
            memcpy(out + o, esc, esc_len);
            o += esc_len;
        } else if (c < 0x20) {
            if (o + 6 >= out_cap) {
                return -1;
            }
            int n = snprintf(out + o, out_cap - o, "\\u%04x", c);
            if (n != 6) {
                return -1;
            }
            o += 6;
        } else {
            if (o + 1 >= out_cap) {
                return -1;
            }
            out[o++] = (char)c;
        }
    }
    out[o] = '\0';
    return (int)o;
}

static int build_text_tts_session_json(char *buf, size_t cap)
{
    char uid[32];
    if (!get_uid(uid, sizeof(uid))) {
        return -1;
    }
    int n = snprintf(
        buf, cap,
        "{\"business\":1,\"conversation_id\":\"\",\"request_type\":5,\"enable_text_reading\":true,"
        "\"interrupt_type\":0,\"query_mode\":2,"
        "\"chat\":{\"bot_id\":\"\",\"conversation_id\":\"\",\"question_id\":\"0\",\"message_id\":\"\","
        "\"uid\":\"%s\",\"new_conversation\":true,\"extra\":{}},"
        "\"tts\":{\"speaker\":\"%s\",\"audio_config\":{\"bit_rate\":32000,\"format\":\"ogg_opus\",\"sample_rate\":24000},"
        "\"extra\":{\"cache_config\":{\"text_type\":1,\"use_cache\":true},\"network_level\":7,"
        "\"post_process\":{\"pitch\":0,\"speech_rate\":1},\"music_ext_for_tts\":\"\"}},"
        "\"extra\":{\"enable_text_simple_report\":true,\"enable_section_report\":true,"
        "\"enable_card_simple_report\":true,\"enable_image_asr_ctx\":true,\"disable_markdown_filter\":true,"
        "\"enable_asr_audio_context\":false,\"is_server_error_retry\":false,\"uid\":\"%s\","
        "\"extra\":\"{\\\"post_process\\\":{\\\"pitch\\\":0,\\\"speech_rate\\\":1},"
        "\\\"cache_config\\\":{\\\"text_type\\\":1,\\\"use_cache\\\":true},"
        "\\\"music_ext_for_tts\\\":\\\"\\\",\\\"network_level\\\":7}\"}}",
        uid, DOUBAO_TTS_SPEAKER, uid);
    if (n < 0 || (size_t)n >= cap) {
        return -1;
    }
    return n;
}

/* Make LLM markdown safe for speech without touching Chinese punctuation. */
static void prepare_tts_text(const char *answer, char *out, size_t out_cap)
{
    size_t o = 0;
    bool last_space = true;
    for (const unsigned char *p = (const unsigned char *)answer; *p && o + 1 < out_cap; p++) {
        unsigned char c = *p;
        if (c == '`' || c == '*') {
            continue;
        }
        if (c == '\r' || c == '\n' || c == '\t') {
            c = ' ';
        }
        if (c == ' ') {
            if (last_space) {
                continue;
            }
            last_space = true;
        } else {
            last_space = false;
        }
        out[o++] = (char)c;
    }
    while (o > 0 && out[o - 1] == ' ') {
        o--;
    }
    out[o] = '\0';
    trim_utf8_tail(out, &o);
}

typedef struct {
    voice_source_t source;
    int error;
} tts_output_t;

/* httpd_ws_send_frame_async does not loop over partial nonblocking writes.
 * Send each complete binary WebSocket frame ourselves so a full TCP buffer
 * cannot truncate a PCM frame and corrupt the browser side stream. */
static bool ws_binary_send_all(int fd, const uint8_t *data, size_t len)
{
    uint8_t header[4];
    header[0] = 0x82; /* FIN + binary */
    size_t hlen;
    if (len <= 125) {
        header[1] = (uint8_t)len;
        hlen = 2;
    } else if (len <= 65535) {
        header[1] = 126;
        header[2] = (uint8_t)(len >> 8);
        header[3] = (uint8_t)len;
        hlen = 4;
    } else {
        return false;
    }
    int stalls = 0;
    for (int part = 0; part < 2; part++) {
        const uint8_t *p = part == 0 ? header : data;
        size_t left = part == 0 ? hlen : len;
        while (left > 0) {
            int n = send(fd, p, left, MSG_DONTWAIT);
            if (n > 0) {
                p += n;
                left -= (size_t)n;
                stalls = 0;
                continue;
            }
            if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) return false;
            if (++stalls > 1500) { /* ~15 s transient backpressure */
                ESP_LOGW(TAG, "web PCM send stalled fd=%d errno=%d", fd, errno);
                return false;
            }
            vTaskDelay(pdMS_TO_TICKS(10));
            xSemaphoreTake(s_lock, portMAX_DELAY);
            int owner_fd = s_ws_fd;
            xSemaphoreGive(s_lock);
            if (owner_fd != fd) return false;
        }
    }
    return true;
}

static int output_pcm(voice_source_t source, const int16_t *pcm, size_t samples)
{
    if (source == SRC_WEB) {
        int fd;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        fd = s_ws_fd;
        xSemaphoreGive(s_lock);
        if (fd < 0) {
            return -1;
        }
        const int16_t *p = pcm;
        size_t left = samples;
        while (left > 0) {
            size_t chunk = left > 480 ? 480 : left;
            if (!ws_binary_send_all(fd, (const uint8_t *)p, chunk * sizeof(int16_t))) return -1;
            p += chunk;
            left -= chunk;
            /* Deliver at ~1.25x real time. This stays below the observed
             * sustainable WiFi rate, avoids filling lwIP's send buffer while
             * the next TTS session is being negotiated, and still grows the
             * browser's WebAudio queue so short TTS handshake gaps are inaudible. */
            TickType_t pace = pdMS_TO_TICKS((chunk + 14) / 15);
            vTaskDelay(pace ? pace : 1);
        }
        return 0;
    }
    if (source == SRC_I2S) {
#if AUDIO_I2S_ENABLED
        return i2s_speaker_write(pcm, samples);
#else
        return -1;
#endif
    }
    return -1;
}

static int tts_pcm_callback(const int16_t *pcm, size_t samples, void *ctx)
{
    tts_output_t *out = (tts_output_t *)ctx;
    int ret = output_pcm(out->source, pcm, samples);
    if (ret != 0) {
        out->error = ret;
    }
    return ret;
}

static bool run_tts_once(voice_source_t source, const char *text)
{
    voice_source_t notify_source = source;
    char *session_json = malloc(1536);
    if (!session_json) {
        notify_error(notify_source, "内存不足");
        return false;
    }
    int n = build_text_tts_session_json(session_json, 1536);
    if (n < 0) {
        free(session_json);
        ESP_LOGE(TAG, "TextTTS session JSON failed");
        notify_error(notify_source, "构造语音合成请求失败");
        return false;
    }
    ESP_LOGI(TAG, "TTS session payload %d bytes", n);

    size_t text_len = strlen(text);
    size_t escaped_cap = text_len * 6 + 2;
    char *escaped = malloc(escaped_cap);
    char *tts_event = malloc(escaped_cap + 16);
    if (!escaped || !tts_event) {
        free(escaped);
        free(tts_event);
        free(session_json);
        notify_error(notify_source, "内存不足");
        return false;
    }
    if (json_escape_text(text, escaped, escaped_cap) < 0) {
        free(escaped);
        free(tts_event);
        free(session_json);
        notify_error(notify_source, "回答文本过长");
        return false;
    }
    snprintf(tts_event, escaped_cap + 16, "{\"text\":\"%s\"}", escaped);
    free(escaped);

    voicegenie_client_t *client = vg_client_create();
    if (!client) {
        free(tts_event);
        free(session_json);
        notify_error(notify_source, "内存不足");
        return false;
    }
    voicegenie_connect_params_t params = {
        .cookie = DOUBAO_COOKIE,
        .user_agent = DOUBAO_USER_AGENT,
        .web_id = DOUBAO_WEB_ID,
        .tea_uuid = DOUBAO_TEA_UUID,
        .web_tab_id = DOUBAO_WEB_TAB_ID,
    };
    esp_err_t err = vg_connect_with_retry(client, &params, 15000);
    if (err != ESP_OK) {
        notify_error(notify_source, "连接豆包语音合成失败");
        free(tts_event);
        free(session_json);
        vg_client_destroy(client);
        return false;
    }
    err = vg_start_session(client, session_json, 15000);
    free(session_json);
    if (err != ESP_OK) {
        notify_error(notify_source, "豆包语音合成会话启动失败");
        free(tts_event);
        vg_client_destroy(client);
        return false;
    }

    bool speaker_open = false;
#if AUDIO_I2S_ENABLED
    if (source == SRC_I2S) {
        err = i2s_speaker_open();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "I2S speaker open failed: %s", esp_err_to_name(err));
            notify_error(notify_source, "I2S 功放初始化失败");
            free(tts_event);
            (void)vg_send_event(client, "CancelSession", "{}");
            vg_client_destroy(client);
            return false;
        }
        speaker_open = true;
    }
#endif
    if (source == SRC_WEB) {
        cJSON *root = cJSON_CreateObject();
        if (root) {
            cJSON_AddStringToObject(root, "type", "state");
            cJSON_AddStringToObject(root, "state", "speaking");
            cJSON_AddStringToObject(root, "message", "豆包语音播放中…");
            cJSON_AddNumberToObject(root, "sample_rate", VOICE_TTS_RATE);
            ws_send_json(root);
        }
    }

    ogg_opus_decoder_t decoder;
    memset(&decoder, 0, sizeof(decoder));
    if (ogg_opus_decoder_init(&decoder, VOICE_TTS_RATE, 1) != OGG_OPUS_OK) {
        ESP_LOGE(TAG, "Opus decoder init failed");
        notify_error(notify_source, "Opus 解码器初始化失败");
        free(tts_event);
#if AUDIO_I2S_ENABLED
        if (speaker_open) {
            i2s_speaker_close();
        }
#endif
        (void)vg_send_event(client, "CancelSession", "{}");
        vg_client_destroy(client);
        return false;
    }

    tts_output_t out = {.source = source, .error = 0};
    bool ended = false;
    bool failed = false;
    ESP_LOGI(TAG, "TTS speak: %s", text);
    esp_err_t send_err = vg_send_event(client, "BidirectionalTTS", tts_event);
    free(tts_event);
    if (send_err == ESP_OK) {
        send_err = vg_send_event(client, "EndTTS", "{}");
    }
    if (send_err != ESP_OK) {
        failed = true;
    }
    int64_t deadline = engine_now_ms() + VOICE_TTS_TIMEOUT_MS;
    while (!failed && engine_now_ms() < deadline) {
        if (notify_source == SRC_WEB && s_lock) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            int owner_fd = s_ws_fd;
            xSemaphoreGive(s_lock);
            if (owner_fd < 0) {
                ESP_LOGI(TAG, "web client disconnected during TTS, aborting turn");
                failed = true;
                break;
            }
        }
        vg_wire_message_t msg;
        err = vg_poll(client, 500, &msg);
        if (err == ESP_ERR_TIMEOUT) {
            continue;
        }
        if (err != ESP_OK) {
            failed = true;
            break;
        }
        if (strcmp(msg.event, "TTSResponse") == 0) {
            if (msg.status_code != 0 && msg.status_code != VG_STATUS_OK) {
                failed = true;
                break;
            }
            if (msg.data && msg.data_len) {
                int ret = ogg_opus_decoder_feed(&decoder, msg.data, msg.data_len,
                                                tts_pcm_callback, &out);
                if (ret != OGG_OPUS_OK) {
                    ESP_LOGE(TAG, "Ogg/Opus decode failed: %d opus=%d", ret, decoder.last_error);
                    notify_error(notify_source, "语音解码失败");
                    failed = true;
                    break;
                }
                if (out.error) {
                    failed = true;
                    break;
                }
            } else {
                ESP_LOGI(TAG, "TTSResponse without audio: len=%u truncated=%d payload=%.*s",
                         (unsigned)msg.payload_len, msg.truncated ? 1 : 0,
                         (int)(msg.payload_len > 180 ? 180 : msg.payload_len),
                         msg.payload ? (const char *)msg.payload : "");
            }
        } else if (strcmp(msg.event, "TTSEnded") == 0) {
            ESP_LOGI(TAG, "TTSEnded status=%ld payload=%.*s", (long)msg.status_code,
                     (int)(msg.payload_len > 180 ? 180 : msg.payload_len),
                     msg.payload ? (const char *)msg.payload : "");
            ended = true;
            break;
        } else if (is_protocol_failure(&msg)) {
            ESP_LOGE(TAG, "TTS %s: code=%ld text=%s", msg.event, (long)msg.status_code, msg.status_text);
            failed = true;
            break;
        } else if (strcmp(msg.event, "Pong") != 0) {
            ESP_LOGI(TAG, "TTS event=%s status=%ld data=%u payload=%.*s", msg.event,
                     (long)msg.status_code, (unsigned)msg.data_len,
                     (int)(msg.payload_len > 160 ? 160 : msg.payload_len),
                     msg.payload ? (const char *)msg.payload : "");
        }
    }
    if (out.error) {
        failed = true;
    }
    bool have_audio = decoder.packets_decoded > 0;
    ESP_LOGI(TAG, "TTS finished: ended=%d failed=%d pages=%u packets=%u samples=%u heap=%u",
             ended ? 1 : 0, failed ? 1 : 0, (unsigned)decoder.pages_seen,
             (unsigned)decoder.packets_decoded, (unsigned)decoder.samples_output,
             (unsigned)esp_get_free_heap_size());
    ogg_opus_decoder_free(&decoder);
#if AUDIO_I2S_ENABLED
    if (speaker_open) {
        i2s_speaker_close();
    }
#else
    (void)speaker_open;
#endif
    if (ended) {
        (void)vg_send_event(client, "FinishSession", "{}");
    } else {
        (void)vg_send_event(client, "CancelSession", "{}");
    }
    vg_client_destroy(client);
    if (!ended || !have_audio || failed) {
        if (ended && !have_audio) {
            notify_error(notify_source, "豆包语音合成未返回音频");
        } else if (!ended && !failed) {
            notify_error(notify_source, "豆包语音合成超时");
        }
        return false;
    }
    return true;
}

/* -------------------------------------------------------------------------- */
/* Streaming chat -> sentence TTS -> Opus decode -> PCM                      */
/* -------------------------------------------------------------------------- */
typedef struct {
    voice_source_t source;
    char sentence[VOICE_TTS_SENTENCE_MAX + 1];
    size_t len;
    bool emit_delta;
    bool any_text;
    bool failed;
    uint32_t sentences_spoken;
} tts_stream_t;

static bool stream_flush_sentence(tts_stream_t *st)
{
    while (st->len > 0 && st->sentence[st->len - 1] == ' ') st->len--;
    if (st->len == 0) return true;
    st->sentence[st->len] = '\0';
    st->sentences_spoken++;
    ESP_LOGI(TAG, "TTS sentence %u (%u bytes, heap=%u)", (unsigned)st->sentences_spoken,
             (unsigned)st->len, (unsigned)esp_get_free_heap_size());
    bool ok = run_tts_once(st->source, st->sentence);
    st->len = 0;
    st->sentence[0] = '\0'; /* sentence storage is reused immediately */
    if (!ok) st->failed = true;
    else vTaskDelay(pdMS_TO_TICKS(150)); /* let WiFi/TCP drain between TLS sessions */
    return ok;
}

static bool utf8_punct(const char *s, size_t len, bool *strong)
{
    unsigned char c = (unsigned char)s[len - 1];
    *strong = true;
    if (c == '.' || c == '!' || c == '?' || c == ';') return true;
    if (len >= 3) {
        const unsigned char *p = (const unsigned char *)s + len - 3;
        if (p[0] == 0xE3 && p[1] == 0x80 && p[2] == 0x82) return true; /* 。 */
        if (p[0] == 0xEF && p[1] == 0xBC &&
            (p[2] == 0x81 || p[2] == 0x9F || p[2] == 0x9B)) return true; /* ！？； */
        if (p[0] == 0xEF && p[1] == 0xBC && (p[2] == 0x8C || p[2] == 0x9A)) {
            *strong = false;
            return true; /* ，： can start playback a little earlier */
        }
    }
    *strong = false;
    return c == ',' || c == ':';
}

static bool stream_append(tts_stream_t *st, const char *delta)
{
    for (const unsigned char *p = (const unsigned char *)delta; *p;) {
        size_t clen = 1;
        if ((*p & 0xE0) == 0xC0) clen = 2;
        else if ((*p & 0xF0) == 0xE0) clen = 3;
        else if ((*p & 0xF8) == 0xF0) clen = 4;
        if ((*p & 0xC0) == 0x80 || clen > 4) { p++; continue; }
        bool ascii = clen == 1;
        unsigned char c = *p;
        bool skip = ascii && (c == '`' || c == '*' || c == '(' || c == ')');
        if (clen == 3 && p[0] == 0xEF && p[1] == 0xBC && (p[2] == 0x88 || p[2] == 0x89)) {
            skip = true; /* full-width parentheses are not useful TTS text */
        }
        if (skip) { p += clen; continue; }
        bool newline = ascii && (c == '\n' || c == '\r');
        if (ascii && (c == ' ' || c == '\t' || c == '\n' || c == '\r')) {
            /* normalize markdown whitespace to one spoken space */
            if (st->len > 0 && st->sentence[st->len - 1] != ' ') {
                if (st->len + 1 > VOICE_TTS_SENTENCE_MAX && !stream_flush_sentence(st)) return false;
                st->sentence[st->len++] = ' ';
            }
        } else {
            if (st->len + clen > VOICE_TTS_SENTENCE_MAX && !stream_flush_sentence(st)) return false;
            memcpy(st->sentence + st->len, p, clen);
            st->len += clen;
            bool strong = false;
            if (utf8_punct(st->sentence, st->len, &strong) &&
                (strong || st->len >= VOICE_TTS_SENTENCE_MAX / 2)) {
                if (!stream_flush_sentence(st)) return false;
            } else if (newline) {
                if (!stream_flush_sentence(st)) return false;
            }
        }
        p += clen;
    }
    return true;
}

/*
 * The chat HTTPS TLS connection and a voicegenie TTS TLS connection cannot be
 * resident at the same time on a PSRAM-less C3 (observed mbedtls_ssl_setup
 * -0x7F00 with <48 KiB free while SSE was still active). Therefore the SSE
 * producer spools only the compact answer text to a dedicated raw flash
 * partition, streaming deltas to the browser immediately. When the HTTPS
 * client is destroyed, the TTS consumer reads that spool in <=192-byte pieces,
 * flushes one bounded sentence buffer at a time, and reuses the same ~181-byte
 * RAM buffer for every sentence. Heap no longer grows with answer length.
 */
#define SPOOL_SECTOR_SIZE 4096
#define SPOOL_READ_CHUNK 192
static const esp_partition_t *s_spool;
static size_t s_spool_len, s_spool_erased;

static bool spool_begin(void)
{
    s_spool = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x40, "tts_spool");
    s_spool_len = 0;
    s_spool_erased = 0;
    if (!s_spool) {
        ESP_LOGE(TAG, "tts_spool partition missing");
        notify_error(SRC_WEB, "缺少 TTS 流式分区，请重新烧录分区表");
        return false;
    }
    return true;
}

static bool spool_append(const char *data, size_t len)
{
    if (!s_spool || len == 0) return s_spool != NULL;
    if (len > s_spool->size - s_spool_len) return false;
    size_t need = s_spool_len + len;
    while (s_spool_erased < need) {
        if (esp_partition_erase_range(s_spool, s_spool_erased, SPOOL_SECTOR_SIZE) != ESP_OK) return false;
        s_spool_erased += SPOOL_SECTOR_SIZE;
    }
    if (esp_partition_write(s_spool, s_spool_len, data, len) != ESP_OK) return false;
    s_spool_len += len;
    return true;
}

static bool stream_delta_cb(const char *delta, void *arg)
{
    tts_stream_t *st = (tts_stream_t *)arg;
    if (!delta || !delta[0]) return true;
    st->any_text = true;
    if (st->emit_delta) notify_delta(st->source, delta);
    return spool_append(delta, strlen(delta));
}

static bool spool_speak(voice_source_t source, uint32_t *sentences_out)
{
    tts_stream_t st;
    memset(&st, 0, sizeof(st));
    st.source = source;
    st.emit_delta = false;
    char chunk[SPOOL_READ_CHUNK + 1];
    size_t off = 0;
    while (off < s_spool_len) {
        size_t n = s_spool_len - off;
        if (n > SPOOL_READ_CHUNK) n = SPOOL_READ_CHUNK;
        if (esp_partition_read(s_spool, off, chunk, n) != ESP_OK) {
            notify_error(source, "读取语音流式缓存失败");
            return false;
        }
        chunk[n] = '\0';
        size_t use = n;
        trim_utf8_tail(chunk, &use); /* do not split a codepoint at chunk boundary */
        if (use == 0) break;
        st.any_text = true;
        if (!stream_append(&st, chunk) || st.failed) return false;
        off += use;
    }
    bool ok = stream_flush_sentence(&st) && !st.failed;
    if (sentences_out) *sentences_out = st.sentences_spoken;
    return ok;
}

static bool stream_run_chat(voice_source_t source, const char *prompt, bool emit_delta,
                            uint32_t *sentences_out)
{
    tts_stream_t st;
    memset(&st, 0, sizeof(st));
    st.source = source;
    st.emit_delta = emit_delta;
    if (!spool_begin()) return false;
    bool ok = app_doubao_chat_stream(prompt, stream_delta_cb, &st);
    if (!ok) {
        ESP_LOGE(TAG, "streaming chat failed (any_text=%d, spool=%u)", st.any_text ? 1 : 0,
                 (unsigned)s_spool_len);
        notify_error(source, "豆包文字回答失败或流式缓存写入失败");
        return false;
    }
    if (!st.any_text || s_spool_len == 0) {
        notify_error(source, "豆包没有返回文字回答");
        return false;
    }
    ESP_LOGI(TAG, "chat stream finished: spool=%u bytes, heap=%u; starting sentence TTS",
             (unsigned)s_spool_len, (unsigned)esp_get_free_heap_size());
    return spool_speak(source, sentences_out);
}

static void run_voice_turn(voice_source_t source)
{
    char *transcript = calloc(VOICE_ASR_TEXT_MAX, 1);
    char *prompt = calloc(VOICE_PROMPT_MAX, 1);
    if (!transcript || !prompt) {
        free(transcript);
        free(prompt);
        notify_error(source, "内存不足，无法开始语音对话");
        notify_state(source, "idle", "就绪");
        return;
    }
    ESP_LOGI(TAG, "voice turn start (source=%s, heap=%u)",
             source == SRC_WEB ? "web" : "i2s", (unsigned)esp_get_free_heap_size());
    if (run_asr(source, transcript, VOICE_ASR_TEXT_MAX)) {
        notify_state(source, "thinking", "正在思考…");
        snprintf(prompt, VOICE_PROMPT_MAX,
                 "请用简洁、自然的口语直接回答，适合语音播报。不要使用 Markdown、代码块、列表、"
                 "表情符号或链接。\n用户说：%s", transcript);
        uint32_t n = 0;
        if (stream_run_chat(source, prompt, true, &n)) {
            ESP_LOGI(TAG, "voice turn complete: %u sentences, heap=%u", (unsigned)n,
                     (unsigned)esp_get_free_heap_size());
        } else {
            ESP_LOGW(TAG, "voice turn ended with streaming error");
        }
        notify_assistant(source, NULL, app_doubao_current_conversation_id());
    }
    notify_state(source, "idle", "就绪");
    free(transcript);
    free(prompt);
}

static void run_text_turn(const char *user_text)
{
    ESP_LOGI(TAG, "text stream start (%u bytes, heap=%u)", (unsigned)strlen(user_text),
             (unsigned)esp_get_free_heap_size());
    notify_state(SRC_WEB, "thinking", "正在思考…");
    uint32_t n = 0;
    if (stream_run_chat(SRC_WEB, user_text, true, &n)) {
        notify_assistant(SRC_WEB, NULL, app_doubao_current_conversation_id());
        ESP_LOGI(TAG, "text turn complete: %u sentences, heap=%u", (unsigned)n,
                 (unsigned)esp_get_free_heap_size());
    } else {
        notify_assistant(SRC_WEB, NULL, app_doubao_current_conversation_id());
    }
    notify_state(SRC_WEB, "idle", "就绪");
}

static void run_speak_turn(const char *text)
{
    tts_stream_t st;
    memset(&st, 0, sizeof(st));
    st.source = SRC_WEB;
    st.emit_delta = false;
    st.any_text = text && text[0];
    bool ok = st.any_text && stream_append(&st, text) && stream_flush_sentence(&st);
    if (!st.any_text) {
        notify_error(SRC_WEB, "没有可朗读的文本");
    } else if (ok) {
        ESP_LOGI(TAG, "speak turn complete: %u sentences, heap=%u", (unsigned)st.sentences_spoken,
                 (unsigned)esp_get_free_heap_size());
    }
    notify_state(SRC_WEB, "idle", "就绪");
}

static void voice_worker_task(void *arg)
{
    (void)arg;
    for (;;) {
        xSemaphoreTake(s_wake, portMAX_DELAY);
        for (;;) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            if (!s_busy) {
                xSemaphoreGive(s_lock);
                break;
            }
            voice_source_t source = s_source;
            bool text_turn = s_turn_text;
            bool speak_turn = s_turn_speak;
            char *text_copy = NULL;
            if (text_turn || speak_turn) {
                text_copy = calloc(1, VOICE_TEXT_INPUT_MAX + 1);
                if (text_copy) {
                    snprintf(text_copy, VOICE_TEXT_INPUT_MAX + 1, "%s", s_pending_text);
                }
            }
            xSemaphoreGive(s_lock);

            if (text_turn || speak_turn) {
                if (text_copy) {
                    if (text_turn) run_text_turn(text_copy);
                    else run_speak_turn(text_copy);
                    free(text_copy);
                } else {
                    notify_error(SRC_WEB, "内存不足");
                    notify_state(SRC_WEB, "idle", "就绪");
                }
            } else {
                run_voice_turn(source);
            }

            bool again = false;
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_busy = false;
            s_source = SRC_NONE;
            s_turn_text = false;
            s_turn_speak = false;
            s_capture_open = false;
            s_stop_requested = false;
#if AUDIO_I2S_ENABLED && AUDIO_I2S_AUTO_LISTEN
            if (source == SRC_I2S) {
                vTaskDelay(pdMS_TO_TICKS(350));
                again = start_turn_locked(SRC_I2S);
            }
#endif
            xSemaphoreGive(s_lock);
            if (!again) {
                break;
            }
        }
    }
}

/* -------------------------------------------------------------------------- */
/* Public control                                                             */
/* -------------------------------------------------------------------------- */

bool voice_engine_is_busy(void)
{
    if (!s_lock) {
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool busy = s_busy;
    xSemaphoreGive(s_lock);
    return busy;
}

void voice_engine_stop(void)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_stop_requested = true;
    s_capture_open = false;
    xSemaphoreGive(s_lock);
}

#if AUDIO_I2S_ENABLED
bool voice_engine_i2s_available(void)
{
    return true;
}

esp_err_t voice_engine_talk_i2s(void)
{
    if (!s_lock) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = ESP_OK;
    if (s_busy) {
        err = ESP_ERR_INVALID_STATE;
    } else if (!start_turn_locked(SRC_I2S)) {
        err = ESP_ERR_INVALID_STATE;
    }
    xSemaphoreGive(s_lock);
    return err;
}
#endif

esp_err_t voice_engine_init(void)
{
    if (s_lock) {
        return ESP_OK;
    }
    s_lock = xSemaphoreCreateMutex();
    s_wake = xSemaphoreCreateBinary();
    s_web_stream = xStreamBufferCreate(VOICE_WEB_STREAM_SIZE, 1);
    if (!s_lock || !s_wake || !s_web_stream) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = start_audio_http();
    if (err != ESP_OK) {
        return err;
    }
    BaseType_t ok = xTaskCreate(voice_worker_task, "voice_engine", VOICE_WORKER_STACK, NULL, 5, &s_worker);
    if (ok != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "voice engine ready, WebSocket /ws on :8080, I2S=%s",
             AUDIO_I2S_ENABLED ? "enabled" : "disabled");
#if AUDIO_I2S_ENABLED && AUDIO_I2S_AUTO_LISTEN
    (void)voice_engine_talk_i2s();
#endif
    return ESP_OK;
}

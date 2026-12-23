#include "frontends.h"
#include "runtime.h"
#include "sentences.h"
#include "transcript.h"
#include "history_wire.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "esp_http_server.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "sdkconfig.h"

/* HTTP runs on its own task. The worker streams output only to the socket
 * that acquired this turn. A disconnect invalidates even a reused fd. */
static SemaphoreHandle_t lock;
static StreamBufferHandle_t mic;
static httpd_handle_t server;
/* One active WebSocket. An audio turn keeps its original owner until idle. */
static int client = -1;
static int owner = -1;
static unsigned client_opus_hz; /* zero selects the legacy PCM path */
/* A continuation must be the next request from the same live socket.
 * Only the worker accesses the reader between submit and idle. */
static int reader_owner = -1;
static sentences_t reader;
static bool claimed;
static bool listening;
static bool overflow;
static bool interrupted;
/* Two sample deadlines bound both the initial burst and sustained lead. */
static int64_t play_until_us;
static int64_t burst_until_us;
/* Only the audio worker writes this block. Idle flushes it after join. */
enum { PCM_BLOCK = 480 }; /* 40 ms at 12 kHz, under one TCP segment */
static int16_t output[PCM_BLOCK];
static size_t pending;
/* Only timings, never transcript or PCM data. Measure gaps on either
 * side of the browser adapter without counting intentional pacing. */
static struct {
    int64_t previous_return;
    int64_t input_gap;
    int64_t ws_write;
    unsigned blocks;
    unsigned min_free;
    unsigned retries;
} timing;

/* Bound retries for a stalled peer. The caller holds the delivery lock. */
static bool write_all(int fd, const uint8_t *data, size_t len)
{
    int64_t deadline = esp_timer_get_time() + 5000000;
    while (len) {
        int n = httpd_socket_send(server, fd, (const char *)data, len, 0);
        if (n <= 0) {
            int err = errno;
            bool retry = n == HTTPD_SOCK_ERR_TIMEOUT;
            if (!retry || esp_timer_get_time() >= deadline) {
                ESP_LOGW("web", "WS write failed rc=%d errno=%d free=%u largest=%u", n, err,
                         (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                         (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
                return false;
            }
            if (fd == owner) timing.retries++;
            vTaskDelay(pdMS_TO_TICKS(10) + 1);
            continue;
        }
        data += n;
        len -= n;
    }
    return true;
}

static bool send_frame(int fd, uint8_t opcode, const void *data, size_t len)
{
    if (fd < 0 || fd != client || len > 65535) return false;
    uint8_t header[] = { 0x80 | opcode, len < 126 ? len : 126, len >> 8, len };
    size_t hlen = len < 126 ? 2 : 4;
    /* All callers hold lock. Send small frames in one TCP write: splitting
     * each header and payload can pin two lwIP segments per audio packet. */
    static uint8_t frame[4 + sizeof(output)];
    if (len <= sizeof(frame) - hlen) {
        memcpy(frame, header, hlen);
        if (len) memcpy(frame + hlen, data, len);
        if (write_all(fd, frame, hlen + len)) return true;
    } else if (write_all(fd, header, hlen) && write_all(fd, data, len)) {
        return true;
    }
    shutdown(fd, SHUT_RDWR);
    return false;
}

static bool send_json(int fd, cJSON *obj)
{
    char *json = obj ? cJSON_PrintUnformatted(obj) : NULL;
    cJSON_Delete(obj);
    if (!json) return false;
    bool ok = send_frame(fd, HTTPD_WS_TYPE_TEXT, json, strlen(json));
    cJSON_free(json);
    return ok;
}

static void capabilities(int fd, const char *format)
{
    const agent_t *a = runtime_agent();
    cJSON *obj = cJSON_CreateObject();
    if (!obj) return;
    cJSON_AddStringToObject(obj, "type", "capabilities");
    cJSON_AddStringToObject(obj, "device", CONFIG_IDF_TARGET);
    cJSON_AddStringToObject(obj, "provider", a->chat->name);
    cJSON_AddStringToObject(obj, "speech_provider", a->speech ? a->speech->name : "none");
    bool chat = agent_has_chat(a), speech = agent_has_speech(a);
    cJSON_AddBoolToObject(obj, "text", chat);
    cJSON_AddBoolToObject(obj, "image", chat && a->chat->image);
    cJSON_AddBoolToObject(obj, "voice", chat && speech && a->speech->recognize);
    cJSON_AddBoolToObject(obj, "interrupt", true);
    cJSON_AddBoolToObject(obj, "history", transcript_ready());
    /* The worker uses a snapshot of the frontend until idle. Do not
     * renegotiate its format while a turn is in flight. */
    if (fd != owner && format) {
        client_opus_hz = speech && !strcmp(format, "ogg_opus") ? a->speech->ogg_opus_hz : 0;
    }
    if (client_opus_hz) cJSON_AddStringToObject(obj, "audio_format", "ogg_opus");
    cJSON_AddBoolToObject(obj, "speech_filter", true);
    bool by_id = agent_has_reply_speech(a);
    cJSON_AddBoolToObject(obj, "speech_by_id", by_id);
    cJSON_AddBoolToObject(obj, "tts", by_id || (speech && a->speech->synthesize));
    send_json(fd, obj);
}

static bool send_event(int fd, agent_event_t kind, const char *value)
{
    static const char *const names[] = {
        [AGENT_LISTENING] = "listening", [AGENT_PARTIAL] = "partial",
        [AGENT_TRANSCRIPT] = "transcript", [AGENT_THINKING] = "thinking",
        [AGENT_DELTA] = "delta", [AGENT_ASSISTANT] = "assistant",
        [AGENT_SPEAKING] = "speaking", [AGENT_ERROR] = "error", [AGENT_IDLE] = "idle",
    };
    cJSON *obj = cJSON_CreateObject();
    if (!obj) return false;
    if (kind == AGENT_LISTENING || kind == AGENT_THINKING ||
        kind == AGENT_SPEAKING || kind == AGENT_IDLE) {
        cJSON_AddStringToObject(obj, "type", "state");
        cJSON_AddStringToObject(obj, "state", names[kind]);
        if (kind == AGENT_SPEAKING) {
            if (client_opus_hz && !cJSON_AddStringToObject(obj, "audio_format", "ogg_opus")) {
                cJSON_Delete(obj);
                return false;
            }
            cJSON_AddNumberToObject(obj, "sample_rate", client_opus_hz ? client_opus_hz : AGENT_OUTPUT_HZ);
        }
    } else {
        cJSON_AddStringToObject(obj, "type", names[kind]);
        const char *key = kind == AGENT_ASSISTANT ? "conversation_id" :
                          kind == AGENT_ERROR ? "message" : "text";
        cJSON_AddStringToObject(obj, key, value);
        if (kind == AGENT_ASSISTANT) {
            cJSON_AddNumberToObject(obj, "history_seq", transcript_seq());
            const agent_speech_ref_t *ref = agent_current_reply(runtime_agent());
            if (ref && !strcmp(ref->conversation_id, value)) {
                cJSON *reply = cJSON_AddObjectToObject(obj, "speech_ref");
                if (reply) {
                    cJSON_AddStringToObject(reply, "conversation_id", ref->conversation_id);
                    cJSON_AddStringToObject(reply, "message_id", ref->message_id);
                    cJSON_AddStringToObject(reply, "question_id", ref->question_id);
                }
            }
        }
    }
    return send_json(fd, obj);
}

static bool event_locked(agent_event_t kind, const char *value)
{
    if (kind == AGENT_LISTENING && owner >= 0) {
        /* A 32 KiB contiguous block isn't guaranteed on a C3. At 16 kHz
         * these sizes retain 512, 384 or 256 ms of microphone input. */
        size_t capacity = 16384;
        for (; capacity >= 8192; capacity -= 4096) {
            mic = xStreamBufferCreate(capacity, 1);
            if (mic) break;
        }
        if (!mic) {
            ESP_LOGW("web", "Cannot allocate microphone buffer");
            return false;
        }
        printf("[web] mic_bytes=%u free=%u largest=%u\n", (unsigned)capacity,
               (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
               (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
        listening = true;
    }
    bool ok = owner >= 0;
    if (kind == AGENT_ERROR || interrupted || !ok) reader_owner = -1;
    if (kind == AGENT_IDLE && ok && pending && !interrupted) {
        ok = send_frame(owner, HTTPD_WS_TYPE_BINARY, output, pending * sizeof(*output));
    }
    if (ok) ok = send_event(owner, kind, value);
    if (kind == AGENT_IDLE) {
        if (timing.blocks) {
            printf("[web] blocks=%u max_audio_wait_ms=%u max_ws_write_ms=%u interrupted=%d min_free=%u retries=%u\n",
                   timing.blocks, (unsigned)(timing.input_gap / 1000),
                   (unsigned)(timing.ws_write / 1000), interrupted, timing.min_free, timing.retries);
        }
        listening = false;
        if (mic) {
            vStreamBufferDelete(mic);
            mic = NULL;
        }
        claimed = false;
        owner = -1;
    }
    return ok;
}

static bool web_event(agent_event_t kind, const char *value, void *ctx)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    bool ok = event_locked(kind, value);
    xSemaphoreGive(lock);
    return ok;
}

static bool playback_interrupted(void *ctx)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    bool stop = interrupted || owner < 0;
    xSemaphoreGive(lock);
    return stop;
}

static void audio_received(void)
{
    int64_t received = esp_timer_get_time();
    if (timing.previous_return && received - timing.previous_return > timing.input_gap)
        timing.input_gap = received - timing.previous_return;
}

static bool send_audio(const void *data, size_t bytes)
{
    int64_t start = esp_timer_get_time();
    xSemaphoreTake(lock, portMAX_DELAY);
    unsigned available = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    if (!timing.blocks || available < timing.min_free) timing.min_free = available;
    bool ok = !interrupted && send_frame(owner, HTTPD_WS_TYPE_BINARY, data, bytes);
    xSemaphoreGive(lock);
    int64_t elapsed = esp_timer_get_time() - start;
    if (elapsed > timing.ws_write) timing.ws_write = elapsed;
    timing.blocks++;
    return ok;
}

/* No sample clock or decode buffers here. Forward the provider's stream
 * directly, yielding the socket lock between bounded binary frames. */
static bool play_ogg_opus(const uint8_t *data, size_t bytes, void *ctx)
{
    audio_received();
    while (bytes) {
        size_t n = bytes > sizeof(output) ? sizeof(output) : bytes;
        if (!send_audio(data, n)) return false;
        data += n;
        bytes -= n;
    }
    timing.previous_return = esp_timer_get_time();
    return true;
}

static bool play(const int16_t *pcm, size_t samples, void *ctx)
{
    audio_received();
    while (samples) {
        size_t n = PCM_BLOCK - pending;
        if (n > samples) n = samples;
        memcpy(output + pending, pcm, n * sizeof(*pcm));
        pcm += n;
        samples -= n;
        pending += n;
        if (pending < PCM_BLOCK) continue;
        bool ok = send_audio(output, sizeof(output));
        pending = 0;
        if (!ok) return false;
        /* The same task drains cloud audio. At 12 kHz let the browser
         * queue up to 10 seconds at 36 KB/s, so a fast provider can finish
         * without its final records sitting unread behind playback. Keep
         * short bursts bounded and retain the existing limits at higher
         * bitrates. The browser still starts on its first short buffer. */
        int64_t now = esp_timer_get_time();
        int64_t duration = (int64_t)PCM_BLOCK * 1000000 / AGENT_OUTPUT_HZ;
        const bool low_rate = AGENT_OUTPUT_HZ == 12000;
        if (play_until_us < now) play_until_us = now;
        if (burst_until_us < now) burst_until_us = now;
        play_until_us += duration;
        burst_until_us += low_rate ? duration * 2 / 3 : duration * 5 / 6;
        int64_t due = play_until_us - (low_rate ? 10000000 : 1600000);
        int64_t earliest = burst_until_us - 5 * duration / 2;
        if (earliest > due) due = earliest;
        while (now < due) {
            if (playback_interrupted(ctx)) return false;
            int wait_ms = (int)((due - now) / 1000);
            vTaskDelay(pdMS_TO_TICKS(wait_ms > 19 ? 19 : wait_ms) + 1);
            now = esp_timer_get_time();
        }
    }
    timing.previous_return = esp_timer_get_time();
    return true;
}

static bool capture(agent_pcm_fn sink, void *sink_ctx, void *ctx)
{
    int16_t block[480];
    int64_t start = esp_timer_get_time() / 1000;
    int64_t last = start;
    bool any = false;
    bool ok = true;
    for (;;) {
        int64_t now = esp_timer_get_time() / 1000;
        if (now - start >= AGENT_CAPTURE_MS || now - last >= (any ? 1500 : 3000)) break;
        xSemaphoreTake(lock, portMAX_DELAY);
        bool disconnected = owner < 0 || overflow;
        /* stop closes the writer. Drain audio queued before that command. */
        bool done = !listening && xStreamBufferIsEmpty(mic);
        xSemaphoreGive(lock);
        if (disconnected || done) break;
        size_t n = xStreamBufferReceive(mic, block, sizeof(block), pdMS_TO_TICKS(50));
        if (!n) continue;
        last = esp_timer_get_time() / 1000;
        any = true;
        if (!sink(block, n / sizeof(*block), sink_ctx)) {
            ok = false;
            break;
        }
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    listening = false;
    ok = ok && any && owner >= 0 && !overflow;
    vStreamBufferDelete(mic);
    mic = NULL;
    xSemaphoreGive(lock);
    return ok;
}

static bool parse_ref(cJSON *obj, agent_speech_ref_t *ref)
{
    if (!cJSON_IsObject(obj)) return false;
    const char *cid = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(obj, "conversation_id"));
    const char *mid = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(obj, "message_id"));
    cJSON *q = cJSON_GetObjectItemCaseSensitive(obj, "question_id");
    const char *qid = q ? cJSON_GetStringValue(q) : "";
    if (!agent_valid_id(cid) || !*cid || !agent_valid_id(mid) || !*mid ||
        !agent_valid_id(qid)) return false;
    strcpy(ref->conversation_id, cid);
    strcpy(ref->message_id, mid);
    strcpy(ref->question_id, qid);
    return true;
}

static const char *submit(int fd, const char *type, cJSON *cmd)
{
    if (claimed) return "设备正在处理上一轮请求";
    if (!strcmp(type, "new")) {
        if (!runtime_reset()) return "设备忙";
        reader_owner = -1;
        send_event(fd, AGENT_IDLE, NULL);
        return NULL;
    }
    agent_request_t r = {0};
    if (!strcmp(type, "text")) r.action = AGENT_TEXT;
    else if (!strcmp(type, "start")) r.action = AGENT_VOICE;
    else if (!strcmp(type, "speak")) r.action = AGENT_SPEAK;
    else return "未知操作";
    cJSON *ref = cJSON_GetObjectItemCaseSensitive(cmd, "speech_ref");
    if (ref && (r.action != AGENT_SPEAK || cJSON_GetObjectItemCaseSensitive(cmd, "text") ||
                !parse_ref(ref, &r.speech_ref))) return "朗读标识无效";
    cJSON *cont = cJSON_GetObjectItemCaseSensitive(cmd, "continuation");
    cJSON *more = cJSON_GetObjectItemCaseSensitive(cmd, "more");
    if ((cont && !cJSON_IsBool(cont)) || (more && !cJSON_IsBool(more)) ||
        ((cont || more) && r.action != AGENT_SPEAK)) return "分段朗读参数无效";
    if (cJSON_IsTrue(cont) && fd != reader_owner) return "朗读已结束，请重新开始";
    r.more = cJSON_IsTrue(more);
    if (r.more || cJSON_IsTrue(cont)) r.reader = &reader;
    cJSON *id = cJSON_GetObjectItemCaseSensitive(cmd, "conversation_id");
    cJSON *image = cJSON_GetObjectItemCaseSensitive(cmd, "image_url");
    cJSON *tts = cJSON_GetObjectItemCaseSensitive(cmd, "tts");
    if ((id && !cJSON_IsString(id)) || (image && !cJSON_IsString(image)) ||
        (tts && !cJSON_IsBool(tts))) return "参数格式错误";
    r.prompt.conversation_id = cJSON_GetStringValue(id);
    r.prompt.image_url = cJSON_GetStringValue(image);
    r.prompt.text = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(cmd, "text"));
    const agent_speech_t *speech = runtime_agent()->speech;
    r.tts = tts ? cJSON_IsTrue(tts) : agent_has_reply_speech(runtime_agent()) ||
            (agent_has_speech(runtime_agent()) && speech->synthesize);
    const agent_frontend_t web = {
        .event = web_event, .play = play, .capture = capture, .interrupted = playback_interrupted,
        .play_ogg_opus = client_opus_hz ? play_ogg_opus : NULL,
    };
    const char *err = runtime_submit(&r, &web);
    if (!err) {
        /* The worker first acquires lock in playback_interrupted(). */
        if (r.reader && !cJSON_IsTrue(cont)) memset(&reader, 0, sizeof(reader));
        reader_owner = r.more ? fd : -1;
        claimed = true;
        owner = fd;
        overflow = false;
        listening = false;
        interrupted = false;
        memset(&timing, 0, sizeof(timing));
        play_until_us = burst_until_us = 0;
        pending = 0;
    }
    return err;
}

static void handle_command(int fd, const char *json)
{
    cJSON *cmd = cJSON_ParseWithOpts(json, NULL, true);
    const char *type = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(cmd, "type"));
    if (type && !strcmp(type, "capabilities")) {
        capabilities(fd, cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(cmd, "audio_format")));
    } else if (type && !strcmp(type, "history")) {
        history_command(fd, cmd, send_json);
    } else if (type && !strcmp(type, "interrupt")) {
        /* Only the owner can interrupt. The worker emits one final idle
         * after the cloud session and all old audio have been released. */
        if (fd == owner) interrupted = true;
    } else if (type && !strcmp(type, "stop")) {
        if (fd == owner) listening = false;
    } else {
        const char *err = type ? submit(fd, type, cmd) : "无法解析设备命令";
        if (err) {
            send_event(fd, AGENT_ERROR, err);
            if (fd != owner) send_event(fd, AGENT_IDLE, NULL);
        }
    }
    cJSON_Delete(cmd);
}

/* Disconnecting a tab may leave a worker finishing its old turn. Do not
 * reassign that turn or any of its audio to the replacement connection. */
static void detach_client(int fd)
{
    if (fd == client) client = -1;
    if (fd == reader_owner) reader_owner = -1;
    if (fd == owner) {
        interrupted = true;
        owner = -1;
        listening = false;
    }
}

static void socket_closed(httpd_handle_t handle, int fd)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    detach_client(fd);
    close(fd);
    xSemaphoreGive(lock);
}

static esp_err_t websocket(httpd_req_t *req)
{
    int fd = httpd_req_to_sockfd(req);
    if (fd < 0 || fd >= FD_SETSIZE) return ESP_FAIL;
    if (req->method == HTTP_GET) {
        /* Take over only after a successful WS upgrade. */
        xSemaphoreTake(lock, portMAX_DELAY);
        int old = client;
        if (old >= 0 && old != fd) detach_client(old);
        client = fd;
        client_opus_hz = 0;
        xSemaphoreGive(lock);
        if (old >= 0 && old != fd && httpd_sess_trigger_close(req->handle, old) != ESP_OK)
            shutdown(old, SHUT_RDWR);
        /* The audio blocks above are already batched. Keep new
         * control messages and the last short block out of Nagle's queue. */
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        struct timeval send_wait = { .tv_sec = 1 };
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &send_wait, sizeof(send_wait));
        return ESP_OK;
    }
    /* Do not hold the delivery lock while reading a partial frame. */
    httpd_ws_frame_t packet = {0};
    esp_err_t err = httpd_ws_recv_frame(req, &packet, 0);
    if (err != ESP_OK) return err;
    if (packet.len > 4096 || !packet.final) return ESP_ERR_INVALID_SIZE;
    uint8_t *rx = malloc(packet.len + 1);
    if (!rx) return ESP_ERR_NO_MEM;
    if (packet.len) {
        packet.payload = rx;
        err = httpd_ws_recv_frame(req, &packet, packet.len);
        if (err != ESP_OK) {
            free(rx);
            return err;
        }
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    if (fd != client) {
        err = ESP_FAIL; /* a replaced socket may still have buffered input */
    } else if (packet.type == HTTPD_WS_TYPE_TEXT) {
        rx[packet.len] = 0;
        handle_command(fd, (char *)rx);
    } else if (packet.type == HTTPD_WS_TYPE_BINARY && owner == fd && listening && packet.len) {
        if (packet.len % sizeof(int16_t) || xStreamBufferSpacesAvailable(mic) < packet.len ||
            xStreamBufferSend(mic, rx, packet.len, 0) != packet.len) {
            overflow = true;
            listening = false;
        }
    } else if (packet.type == HTTPD_WS_TYPE_PING) {
        send_frame(fd, HTTPD_WS_TYPE_PONG, rx, packet.len);
    } else if (packet.type == HTTPD_WS_TYPE_CLOSE) {
        send_frame(fd, HTTPD_WS_TYPE_CLOSE, rx, packet.len);
        err = ESP_FAIL;  /* let HTTPD dispose of the socket via socket_closed */
    }
    xSemaphoreGive(lock);
    free(rx);
    return err;
}

esp_err_t web_start(void)
{
    lock = xSemaphoreCreateMutex();
    if (!lock) return ESP_ERR_NO_MEM;
    /* Allow one extra socket while a new tab takes over the active WS. */
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = 8080;
    cfg.stack_size = 8192;
    cfg.close_fn = socket_closed;
    cfg.max_open_sockets = 2;
    cfg.lru_purge_enable = false;
    esp_err_t err = httpd_start(&server, &cfg);
    if (err == ESP_OK) {
        const httpd_uri_t ws = {
            .uri = "/ws", .method = HTTP_GET, .handler = websocket,
            .is_websocket = true, .handle_ws_control_frames = true,
        };
        err = httpd_register_uri_handler(server, &ws);
        if (err != ESP_OK) httpd_stop(server);
    }
    if (err != ESP_OK) {
        server = NULL;
        vSemaphoreDelete(lock);
        lock = NULL;
    }
    return err;
}

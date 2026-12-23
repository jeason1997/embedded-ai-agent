#include "agent.h"
#include "reply_context.h"
#include "device_config.h"
#include "voicegenie.h"
#include "ogg_opus_decoder.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "doubao_speech";

#ifndef DOUBAO_TTS_SPEAKER
#define DOUBAO_TTS_SPEAKER "zh_female_taozi_conversation_v4_wvae_bigtts"
#endif
#ifndef DOUBAO_BOT_ID
#define DOUBAO_BOT_ID "7338286299411103781"
#endif

#define VOICE_ASR_TEXT_MAX 1024
#define VOICE_TTS_TIMEOUT_MS 90000
#define VOICE_ASR_FINISH_TIMEOUT_MS 20000

static int64_t engine_now_ms(void)
{
    return esp_timer_get_time() / 1000;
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
    agent_delta_fn partial;
    void *ctx;
    bool cancelled;
    bool ended;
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
    if (is_final) {
        append_text(res->final_text, res->final_cap, &res->final_len, jtext->valuestring);
        trim_utf8_tail(res->final_text, &res->final_len);
        res->last_interim[0] = '\0';
    } else {
        copy_text(res->last_interim, sizeof(res->last_interim), jtext->valuestring);
        if (!res->partial(jtext->valuestring, res->ctx)) res->cancelled = true;
    }
    cJSON_Delete(root);
}

static bool poll_asr_nonblocking(voicegenie_client_t *client, asr_result_t *res)
{
    vg_wire_message_t msg;
    esp_err_t err;
    while ((err = vg_poll(client, 0, &msg)) == ESP_OK) {
        if (strcmp(msg.event, "ASRResponse") == 0) {
            if (msg.status_code != 0 && msg.status_code != VG_STATUS_OK) {
                return false;
            }
            handle_asr_response(&msg, res);
            if (res->cancelled) return false;
        } else if (strcmp(msg.event, "ASREnded") == 0) {
            /* Server-side VAD may finish before the microphone is stopped. */
            res->ended = !msg.status_code || msg.status_code == VG_STATUS_OK;
            return false;
        } else if (is_protocol_failure(&msg)) {
            ESP_LOGE(TAG, "ASR %s: code=%ld text=%s", msg.event, (long)msg.status_code, msg.status_text);
            return false;
        }
    }
    return err == ESP_ERR_TIMEOUT;
}


/* Mirror the routing fields of the web client's chat TTS for a live reply.
 * Omit absent fields. Non-live replays keep their original request. */
static bool add_live_context(char *buf, int cap, const doubao_reply_context_t *c)
{
    cJSON *root = cJSON_Parse(buf);
    cJSON *chat = cJSON_GetObjectItemCaseSensitive(root, "chat");
    cJSON *nested = cJSON_GetObjectItemCaseSensitive(chat, "extra");
    cJSON *tts = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(root, "tts"), "extra");
    cJSON *extra = cJSON_GetObjectItemCaseSensitive(root, "extra");
    cJSON *encoded = cJSON_GetObjectItemCaseSensitive(extra, "extra");
    cJSON *inner = cJSON_IsString(encoded) ? cJSON_Parse(encoded->valuestring) : NULL;
    struct field { const char *key, *value; cJSON *targets[5]; } fields[] = {
        {"query_local_message_id", c->query_local_id, {chat, nested, tts, extra, inner}},
        {"local_message_id", c->local_id, {chat}},
        {"section_id", c->section, {chat, extra, inner}},
        {"reply_unique_key", c->unique_key, {chat, nested, extra, inner}},
        {"chat_next", c->chat_next, {chat, nested, tts, extra, inner}},
    };
    bool ok = root && inner && chat && nested && tts && extra;
    for (size_t i = 0; ok && i < sizeof(fields)/sizeof(fields[0]); i++) {
        if (!*fields[i].value) continue;
        for (int j = 0; ok && j < 5 && fields[i].targets[j]; j++)
            ok = cJSON_AddStringToObject(fields[i].targets[j], fields[i].key, fields[i].value) != NULL;
    }
    char *metadata = ok ? cJSON_PrintUnformatted(inner) : NULL;
    ok = metadata && cJSON_SetValuestring(encoded, metadata) &&
         cJSON_PrintPreallocated(root, buf, cap, false);
    cJSON_free(metadata);
    cJSON_Delete(inner);
    cJSON_Delete(root);
    printf("[tts] live routing local=%d section=%d key=%d next=%d\n",
           !!*c->local_id, !!*c->section, !!*c->unique_key, !!*c->chat_next);
    return ok;
}

/* ChatTTS locates the provider's original reply. Do not put any answer
 * text into the session, even when a previous attempt failed. Keep the
 * counterintuitive disable_markdown_filter=true used by the web client's
 * MESSAGE_VOICE_BUTTON -> CHAT_TTS -> StartTTS request. */
static int build_reply_json(char *buf, size_t cap, const agent_speech_ref_t *ref)
{
    char uid[32];
    if (!get_uid(uid, sizeof(uid))) return -1;
    int n = snprintf(buf, cap,
        "{\"business\":1,\"conversation_id\":\"%s\",\"request_type\":4,"
        "\"enable_text_reading\":true,\"interrupt_type\":0,\"query_mode\":2,"
        "\"chat\":{\"bot_id\":\"%s\",\"conversation_id\":\"%s\",\"question_id\":\"%s\","
        "\"message_id\":\"%s\",\"uid\":\"%s\",\"new_conversation\":false,"
        "\"enable_toast_reading\":\"true\",\"extra\":{}},"
        "\"tts\":{\"speaker\":\"%s\",\"audio_config\":{\"bit_rate\":32000,"
        "\"format\":\"ogg_opus\",\"sample_rate\":24000},"
        "\"extra\":{\"post_process\":{\"pitch\":0,\"speech_rate\":1}}},"
        "\"extra\":{\"enable_toast_reading\":\"true\",\"uid\":\"%s\","
        "\"enable_text_simple_report\":true,\"enable_section_report\":true,"
        "\"enable_card_simple_report\":true,\"enable_image_asr_ctx\":true,"
        "\"disable_markdown_filter\":true,\"enable_asr_audio_context\":false,"
        "\"is_server_error_retry\":false,"
        "\"extra\":\"{\\\"post_process\\\":{\\\"pitch\\\":0,\\\"speech_rate\\\":1},"
        "\\\"music_ext_for_tts\\\":\\\"\\\",\\\"network_level\\\":8}\"}}",
        ref->conversation_id, DOUBAO_BOT_ID, ref->conversation_id, ref->question_id,
        ref->message_id, uid, DOUBAO_TTS_SPEAKER, uid);
    return n < 0 || (size_t)n >= cap ? -1 : n;
}

/* Cached synthesis waits for EndTTS to look up the complete text. Turn it
 * off in both sets of parameters so audio can arrive during generation. */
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
        "\"uid\":\"%s\",\"new_conversation\":false,\"extra\":{}},"
        "\"tts\":{\"speaker\":\"%s\",\"audio_config\":{\"bit_rate\":32000,\"format\":\"ogg_opus\",\"sample_rate\":24000},"
        "\"extra\":{\"cache_config\":{\"text_type\":1,\"use_cache\":false},\"network_level\":7,"
        "\"post_process\":{\"pitch\":0,\"speech_rate\":1},\"music_ext_for_tts\":\"\"}},"
        "\"extra\":{\"enable_text_simple_report\":true,\"enable_section_report\":true,"
        "\"enable_card_simple_report\":true,\"enable_image_asr_ctx\":true,\"disable_markdown_filter\":false,"
        "\"enable_asr_audio_context\":false,\"is_server_error_retry\":false,\"uid\":\"%s\","
        "\"extra\":\"{\\\"post_process\\\":{\\\"pitch\\\":0,\\\"speech_rate\\\":1},"
        "\\\"cache_config\\\":{\\\"text_type\\\":1,\\\"use_cache\\\":false},"
        "\\\"music_ext_for_tts\\\":\\\"\\\",\\\"network_level\\\":7}\"}}",
        uid, DOUBAO_TTS_SPEAKER, uid);
    if (n < 0 || (size_t)n >= cap) {
        return -1;
    }
    return n;
}

/* A 120 ms TaskRequest fits in a single 4 KiB outgoing TLS record,
 * including the protocol envelope. Avoid duplicate 10 KiB buffers while
 * the device is also serving the encrypted microphone connection. */
enum { BATCH_BYTES = AGENT_INPUT_HZ * 120 / 1000 * sizeof(int16_t) };
typedef struct {
    voicegenie_client_t *client;
    asr_result_t *result;
    uint8_t *data;
    size_t used;
    bool sent;
} uplink_t;

static bool flush_batch(uplink_t *u)
{
    if (!u->used) return true;
    memset(u->data + u->used, 0, BATCH_BYTES - u->used);
    if (vg_send_task_request(u->client, u->data, BATCH_BYTES) != ESP_OK) return false;
    u->used = 0;
    u->sent = true;
    return poll_asr_nonblocking(u->client, u->result);
}

static bool upload(const int16_t *pcm, size_t samples, void *ctx)
{
    uplink_t *u = ctx;
    const uint8_t *p = (const uint8_t *)pcm;
    size_t remaining = samples * sizeof(*pcm);
    while (remaining) {
        size_t n = BATCH_BYTES - u->used;
        if (n > remaining) n = remaining;
        memcpy(u->data + u->used, p, n);
        p += n;
        u->used += n;
        remaining -= n;
        if (u->used == BATCH_BYTES && !flush_batch(u)) return false;
    }
    return true;
}

static voicegenie_client_t *open_session(bool asr, const agent_synthesis_t *stream,
                                         const agent_speech_ref_t *ref, agent_reply_poll_fn poll)
{
    static const voicegenie_connect_params_t params = {
        .cookie = DOUBAO_COOKIE,
        .user_agent = DOUBAO_USER_AGENT,
        .web_id = DOUBAO_WEB_ID,
        .tea_uuid = DOUBAO_TEA_UUID,
        .web_tab_id = DOUBAO_WEB_TAB_ID,
    };
    voicegenie_client_t *client = vg_client_create();
    if (!client) return NULL;
    int64_t start = engine_now_ms();
    const char *stage = "connect";
    char *json = NULL;
    if ((asr ? vg_connect_with_retry(client, &params, 15000) :
               vg_connect(client, &params, 8000)) != ESP_OK) goto fail;
    if (stream && stream->interrupted(stream->ctx)) goto fail;
    stage = "StartTask";
    if (vg_start_task(client, poll ? 4000 : 15000) != ESP_OK) goto fail;
    int64_t ready = engine_now_ms();
    if (poll) {
        /* TLS and StartTask overlap model latency. Neither carries text or
         * a message ID. The producer publishes a stable ID at first delta. */
        stage = "answer";
        while (!poll(stream->ctx, &ref)) {
            if (stream->interrupted(stream->ctx) || !vg_keepalive(client)) goto fail;
            vTaskDelay(pdMS_TO_TICKS(10) + 1);
        }
        if (!ref || stream->interrupted(stream->ctx)) goto fail;
    }
    stage = "payload";
    size_t cap = poll ? 3584 : 2048;
    json = malloc(cap);
    if (!json) goto fail;
    int len = asr ? build_asr_session_json(json, cap) :
              ref ? build_reply_json(json, cap, ref) : build_text_tts_session_json(json, cap);
    if (len <= 0) goto fail;
    if (poll && ref->live_context && !add_live_context(json, cap, ref->live_context)) goto fail;
    int64_t begin = engine_now_ms();
    stage = "StartSession";
    if (vg_start_session(client, json, poll ? 4000 : 15000) != ESP_OK) goto fail;
    if (ref) {
        stage = "StartTTS";
        if (stream->interrupted(stream->ctx) || vg_send_event(client, "StartTTS", json) != ESP_OK)
            goto fail;
        printf("[tts] ChatTTS by ID, question=%d warm=%d connect_ms=%u wait_ms=%u session_ms=%u\n",
               !!ref->question_id[0], !!poll, (unsigned)(ready-start),
               (unsigned)(begin-ready), (unsigned)(engine_now_ms()-begin));
    }
    free(json);
    return client;
fail:
    if (ref || poll) printf("[tts] stopped at %s after %u ms\n", stage, (unsigned)(engine_now_ms()-start));
    vg_client_destroy(client);
    free(json);
    return NULL;
}

static void close_session(voicegenie_client_t *client, bool ended)
{
    (void)vg_send_event(client, ended ? "FinishSession" : "CancelSession", "{}");
    vg_client_destroy(client);
}

static const char *recognize(agent_capture_fn capture, agent_delta_fn partial, void *ctx,
                             char *transcript, size_t capacity)
{
    transcript[0] = 0;
    voicegenie_client_t *client = open_session(true, NULL, NULL, NULL);
    if (!client) return "无法启动语音识别，请检查网络和语音服务配置";
    asr_result_t res = {
        .final_text = transcript, .final_cap = capacity, .partial = partial, .ctx = ctx,
    };
    uplink_t u = { .client = client, .result = &res, .data = malloc(BATCH_BYTES) };
    bool captured = u.data && capture(upload, &u, ctx) && flush_batch(&u) && u.sent;
    free(u.data);
    bool ended = res.ended;
    if (captured && !ended && vg_send_event(client, "EndASR", "{}") == ESP_OK) {
        int64_t deadline = engine_now_ms() + VOICE_ASR_FINISH_TIMEOUT_MS;
        while (engine_now_ms() < deadline) {
            vg_wire_message_t msg;
            esp_err_t err = vg_poll(client, 500, &msg);
            if (err == ESP_ERR_TIMEOUT) continue;
            if (err != ESP_OK || is_protocol_failure(&msg)) break;
            if (strcmp(msg.event, "ASRResponse") == 0) {
                if (msg.status_code && msg.status_code != VG_STATUS_OK) break;
                handle_asr_response(&msg, &res);
                if (res.cancelled) break;
            } else if (strcmp(msg.event, "ASREnded") == 0) {
                ended = !msg.status_code || msg.status_code == VG_STATUS_OK;
                break;
            }
        }
    }
    close_session(client, ended);
    if (!captured && !ended) return "没有收到有效音频或音频上传中断";
    if (!ended) return "语音识别失败或超时";
    if (!res.final_len && res.last_interim[0]) {
        copy_text(transcript, capacity, res.last_interim);
        res.final_len = strlen(transcript);
    }
    trim_utf8_tail(transcript, &res.final_len);
    return res.final_len ? NULL : "没有识别到清晰语音";
}

typedef struct {
    const agent_synthesis_t *stream;
    voicegenie_client_t *client;
    ogg_opus_decoder_t decoder;
    size_t forwarded_bytes;
    bool live;
    int64_t grace_start;
    int64_t last_audio;
    unsigned chunks;
    bool ended;
} tts_session_t;

static bool stopped(tts_session_t *s)
{
    return s->stream->interrupted(s->stream->ctx);
}

static int deliver(const int16_t *pcm, size_t samples, void *arg)
{
    tts_session_t *s = arg;
    if (stopped(s) || !vg_keepalive(s->client) ||
        !s->stream->play(pcm, samples, s->stream->ctx)) return -1;
    s->last_audio = engine_now_ms();
    return 0;
}

static bool poll_audio(tts_session_t *s, int wait_ms)
{
    if (stopped(s) || engine_now_ms() - s->last_audio >= VOICE_TTS_TIMEOUT_MS) return false;
    /* Some early ID requests never produce audio. Once chat has confirmed
     * the answer, let the core retry its final ID instead of waiting for the
     * server's idle timeout. Never restart a stream after any audio. */
    if (s->live && !s->forwarded_bytes && !s->decoder.decoder &&
        s->stream->answer_finished(s->stream->ctx)) {
        if (!s->grace_start) s->grace_start = engine_now_ms();
        if (engine_now_ms() - s->grace_start > 1400) {
            puts("[tts] no live audio, retry confirmed ID");
            return false;
        }
    }
    vg_wire_message_t msg;
    esp_err_t err = vg_poll(s->client, wait_ms, &msg);
    if (err == ESP_ERR_TIMEOUT) return true;
    if (err != ESP_OK || msg.truncated) return false;
    if (is_protocol_failure(&msg)) {
        printf("[tts] %s status=%ld\n", msg.event, (long)msg.status_code);
        return false;
    }
    if (!strcmp(msg.event, "TTSResponse")) {
        if (msg.status_code && msg.status_code != VG_STATUS_OK) return false;
        if (msg.data_len && msg.data) {
            if (!s->forwarded_bytes && !s->decoder.decoder)
                printf("[tts] first_audio_ms=%u\n", (unsigned)(engine_now_ms()-s->last_audio));
            s->last_audio = engine_now_ms();
            /* TTSResponse.data is already Ogg Opus. The next vg_poll reuses
             * its receive buffer, so deliver each slice synchronously. */
            if (s->stream->play_ogg_opus) {
                if (!s->stream->play_ogg_opus(msg.data, msg.data_len, s->stream->ctx)) return false;
                s->forwarded_bytes += msg.data_len;
                return true;
            }
            if (!s->decoder.decoder &&
                ogg_opus_decoder_init(&s->decoder, AGENT_OUTPUT_HZ, 1) != OGG_OPUS_OK) return false;
            int status = ogg_opus_decoder_feed(&s->decoder, msg.data, msg.data_len, deliver, s);
            if (status != OGG_OPUS_OK) {
                if (!stopped(s)) ESP_LOGW(TAG, "Audio decode failed (%d)", status);
                return false;
            }
        }
    } else if (!strcmp(msg.event, "TTSEnded")) {
        if (msg.status_code && msg.status_code != VG_STATUS_OK) return false;
        s->ended = true;
    }
    return true;
}

static bool connect_tts(tts_session_t *s)
{
    s->client = open_session(false, s->stream, NULL, NULL);
    s->last_audio = engine_now_ms();
    return s->client != NULL;
}

static bool send_text(const char *text, void *ctx)
{
    tts_session_t *s = ctx;
    if (stopped(s) || s->ended) return false;
    /* When the chat stream pauses, drain audio already produced by the
     * service. Do not block the separate chat producer on audio playback. */
    /* A manual code-only segment needs no network connection. */
    if (!s->client && !connect_tts(s)) return false;
    if (!text) return poll_audio(s, 40);
    cJSON *body = cJSON_CreateObject();
    char *payload = body && cJSON_AddStringToObject(body, "text", text)
                      ? cJSON_PrintUnformatted(body) : NULL;
    cJSON_Delete(body);
    bool ok = payload && vg_send_event(s->client, "BidirectionalTTS", payload) == ESP_OK;
    cJSON_free(payload);
    if (!ok) return false;
    if (!s->chunks) puts("[tts] TextTTS");
    s->chunks++;
    return s->chunks % 3 != 0 || poll_audio(s, 0);
}

static const char *finish_audio(tts_session_t *session, bool ok)
{
    while (ok && !session->ended) ok = poll_audio(session, 120);
    bool cancelled = stopped(session);
    /* The native reader can skip an entire code block. TextTTS was only
     * started when it had visible text and must produce a complete stream. */
    bool silent = !session->chunks && !session->decoder.decoder && !session->forwarded_bytes;
    /* When forwarding, the receiving decoder checks Ogg completeness. */
    ok = ok && session->ended &&
         (silent || session->forwarded_bytes || ogg_opus_decoder_complete(&session->decoder));
    ESP_LOGI(TAG, "chunks=%u samples=%u opus_bytes=%u ended=%d interrupted=%d heap=%u",
           session->chunks, (unsigned)session->decoder.samples_output,
           (unsigned)session->forwarded_bytes, session->ended, cancelled,
           (unsigned)esp_get_free_heap_size());
    ogg_opus_decoder_free(&session->decoder);
    close_session(session->client, session->ended);
    return ok || cancelled ? NULL : "语音合成、解码或输出中断";
}

static bool accepts_reply(const char *provider)
{
    return provider && !strcmp(provider, "doubao");
}

static const char *native_reply(const agent_speech_ref_t *ref, const agent_synthesis_t *stream,
                                agent_reply_poll_fn poll)
{
    if (stream->interrupted(stream->ctx)) return NULL;
    tts_session_t s = { .stream = stream, .live = poll != NULL };
    s.client = open_session(false, stream, ref, poll);
    if (!s.client) return "无法启动豆包消息朗读";
    s.last_audio = engine_now_ms();
    return finish_audio(&s, true);
}

static const char *read_reply(const agent_speech_ref_t *ref, const agent_synthesis_t *stream)
{
    return native_reply(ref, stream, NULL);
}

static const char *stream_reply(const agent_synthesis_t *stream, agent_reply_poll_fn poll)
{
    return native_reply(NULL, stream, poll);
}

static const char *synthesize(const agent_synthesis_t *stream)
{
    tts_session_t s = { .stream = stream };
    if (stopped(&s)) return NULL;
    if (stream->streaming && !connect_tts(&s)) return "无法启动语音合成，请检查网络和语音服务配置";
    bool ok = stream->produce(send_text, &s, stream->ctx);
    if (!s.chunks) {
        /* Silence is a successful result for a code-only response. */
        ogg_opus_decoder_free(&s.decoder);
        if (s.client) close_session(s.client, false);
        return ok || stopped(&s) ? NULL : "无法启动语音合成或读取待朗读文本";
    }
    ok = ok && !s.ended && !stopped(&s) && vg_send_event(s.client, "EndTTS", "{}") == ESP_OK;
    return finish_audio(&s, ok);
}

static bool configured(void)
{
    char uid[32];
    return DOUBAO_COOKIE[0] && DOUBAO_DEVICE_ID[0] && DOUBAO_WEB_ID[0] &&
           get_uid(uid, sizeof(uid));
}

const agent_speech_t doubao_speech = {
    .configured = configured,
    .ogg_opus_hz = 24000, /* matches the audio_config of both TTS requests */
    .accepts_reply = accepts_reply, .read_reply = read_reply, .stream_reply = stream_reply,
    .name = "doubao", .recognize = recognize, .synthesize = synthesize,
};

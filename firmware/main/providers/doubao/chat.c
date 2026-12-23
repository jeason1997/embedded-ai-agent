#include "agent.h"
#include "reply_context.h"
#include "a_bogus.h"
#include "device_config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/time.h>
#include "esp_log.h"
#include "esp_random.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "cJSON.h"

#ifndef DEFAULT_CONVERSATION_ID
#define DEFAULT_CONVERSATION_ID ""
#endif

static const doubao_params_t s_params = {
    .device_id = DOUBAO_DEVICE_ID,
    .web_id = DOUBAO_WEB_ID,
    .tea_uuid = DOUBAO_TEA_UUID,
    .web_tab_id = DOUBAO_WEB_TAB_ID,
    .fp = DOUBAO_FP,
    .ms_token = DOUBAO_MS_TOKEN,
    .user_agent = DOUBAO_USER_AGENT,
};

/* The inner JSON and the signed URL never need to coexist. */
#define WORK_CAP 3200
#define BODY_CAP 7200
#define ORIGIN "https://www.doubao.com"

static uint64_t now_ms(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000ULL + (uint64_t)tv.tv_usec / 1000ULL;
}

/* -------------------------------------------------------------------------- */
/* JSON helpers and request body                                              */
/* -------------------------------------------------------------------------- */
static int json_escape(const char *in, char *out, size_t outsz) {
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p; ++p) {
        unsigned c = *p;
        if (c == '"' || c == '\\') {
            if (o + 2 >= outsz) return -1;
            out[o++] = '\\'; out[o++] = (char)c;
        } else if (c == '\n') { if (o + 2 >= outsz) return -1; out[o++] = '\\'; out[o++] = 'n'; }
        else if (c == '\r') { if (o + 2 >= outsz) return -1; out[o++] = '\\'; out[o++] = 'r'; }
        else if (c == '\t') { if (o + 2 >= outsz) return -1; out[o++] = '\\'; out[o++] = 't'; }
        else if (c < 0x20) {
            if (o + 6 >= outsz) return -1;
            int n = snprintf(out + o, outsz - o, "\\u%04x", c);
            if (n < 0) return -1;
            o += (size_t)n;
        } else {
            if (o + 1 >= outsz) return -1;
            out[o++] = (char)c;
        }
    }
    out[o] = 0;
    return (int)o;
}

static void gen_uuid(char out[37]) {
    uint8_t b[16];
    esp_fill_random(b, sizeof(b));
    b[6] = (uint8_t)((b[6] & 0x0f) | 0x40);
    b[8] = (uint8_t)((b[8] & 0x3f) | 0x80);
    snprintf(out, 37,
             "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
}

static int build_body(char *body, char *inner, const char *text, const char *cid, char *uuid) {
    bool need_create = (cid == NULL || cid[0] == 0 || strcmp(cid, "0") == 0);
    const char prefix[] = "{\"text\":\"";
    const char suffix[] = "\"}";
    size_t offset = sizeof(prefix) - 1;
    memcpy(inner, prefix, offset);
    int len = json_escape(text, inner + offset, WORK_CAP - offset - (sizeof(suffix) - 1));
    if (len < 0) return -1;
    memcpy(inner + offset + len, suffix, sizeof(suffix));
    char local_id[40];
    gen_uuid(uuid);
    uint32_t r1 = esp_random() % 100000000u;
    uint32_t r2 = esp_random() % 100000000u;
    snprintf(local_id, sizeof(local_id), "local_%08u%08u", (unsigned)r1, (unsigned)r2);
    int n = snprintf(body, BODY_CAP,
        "{\"bot_id\":\"7338286299411103781\","
        "\"completion_option\":{\"is_regen\":false,\"with_suggest\":false,\"need_create_conversation\":%s,"
        "\"launch_stage\":1,\"use_auto_cot\":false,\"use_deep_think\":false},"
        "\"conversation_id\":\"%s\",\"local_conversation_id\":\"%s\",\"local_message_id\":\"%s\","
        "\"messages\":[{\"content\":\"",
        need_create ? "true" : "false", need_create ? "0" : cid, local_id, uuid);
    if (n < 0 || n >= BODY_CAP) return -1;
    len = json_escape(inner, body + n, BODY_CAP - n);
    if (len < 0) return -1;
    n += len;
    int tail = snprintf(body + n, BODY_CAP - n,
        "\",\"content_type\":2001,\"attachments\":[],\"references\":[]}],"
        "\"ext\":{\"fp\":\"%s\"}}", DOUBAO_FP);
    if (tail < 0 || tail >= BODY_CAP - n) return -1;
    return n + tail;
}

/* -------------------------------------------------------------------------- */
/* SSE parsing (streaming line by line inside the HTTP data callback)         */
/* -------------------------------------------------------------------------- */
typedef struct {
    char line[4096];
    size_t line_len;
    agent_speech_ref_t reply;
    doubao_reply_context_t routing;
    bool logged_missing_id;
    int error_code;
    char error_msg[160];
    int answer_chars;
    bool done;
    bool oversized;
    agent_delta_fn delta_cb;
    void *delta_ctx;
    bool delta_failed;
} sse_ctx_t;

static sse_ctx_t s_sse;

static void copy_str(char *dst, size_t dstsz, const char *src) {
    if (!src) src = "";
    snprintf(dst, dstsz, "%s", src);
}

/* agw-js-conv requests strings. A cJSON double would lose low bits of an ID. */
static const char *server_id(const cJSON *object, const char *key) {
    const char *id = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(object, key));
    return id && *id && strcmp(id, "0") && strncmp(id, "local_", 6) &&
           agent_valid_id(id) ? id : NULL;
}

static const agent_speech_ref_t *current_reply(void) {
    const agent_speech_ref_t *r = &s_sse.reply;
    return r->conversation_id[0] && r->message_id[0] ? r : NULL;
}

static bool user_message(const cJSON *object) {
    const char *role = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(object, "role"));
    if (!role) role = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(object, "sender_type"));
    return (role && (!strcasecmp(role, "user") || !strcasecmp(role, "human"))) ||
           cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(object, "is_from_user"));
}

static void log_fields(const char *scope, const cJSON *object) {
    const cJSON *item;
    cJSON_ArrayForEach(item, object) {
        if (item->string) ESP_LOGD("doubao_chat", "SSE field %s.%.48s", scope, item->string);
    }
}

static void capture_string(char *dst, size_t cap, const cJSON *obj, const char *key)
{
    const char *s = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(obj, key));
    if (!*dst && s && *s && strlen(s) < cap) strcpy(dst, s);
}

/* Only answer events carry the message to read. In particular, an ACK's
 * message_id identifies the question. reply_id points back to that question. */
static void observe_answer(const cJSON *inner, const cJSON *message) {
    agent_speech_ref_t *r = &s_sse.reply;
    if (!r->live_context) {
        doubao_reply_context_t *c = &s_sse.routing;
        const cJSON *ext = cJSON_GetObjectItemCaseSensitive(message, "ext");
        capture_string(c->local_id, sizeof(c->local_id), message, "local_message_id");
        capture_string(c->local_id, sizeof(c->local_id), message, "unique_id");
        capture_string(c->section, sizeof(c->section), message, "section_id");
        capture_string(c->unique_key, sizeof(c->unique_key), ext, "reply_unique_key");
        capture_string(c->chat_next, sizeof(c->chat_next), ext, "chat_next");
    }
    const char *question = server_id(message, "reply_id");
    if (!question) question = server_id(inner, "reply_id");
    if (!question) question = server_id(inner, "question_id");
    if (!question) question = server_id(message, "question_id");
    if (question && !r->question_id[0]) {
        copy_str(r->question_id, sizeof(r->question_id), question);
        if (!strcmp(r->message_id, question)) r->message_id[0] = 0;
    }
    if (!r->message_id[0]) {
        const char *answer = server_id(message, "message_id");
        if (!answer || !strcmp(answer, r->question_id)) answer = server_id(inner, "message_id");
        if (answer && strcmp(answer, r->question_id)) {
            copy_str(r->message_id, sizeof(r->message_id), answer);
        }
    }
    if (!s_sse.logged_missing_id && (!current_reply() || !r->question_id[0])) {
        s_sse.logged_missing_id = true;
        log_fields("event_data", inner);
        log_fields("message", message);
    }
}

static void process_sse_line(const char *line) {
    while (*line == ' ') line++;
    if (strncmp(line, "data:", 5) != 0) return;
    line += 5;
    while (*line == ' ') line++;
    if (!*line || strcmp(line, "[DONE]") == 0) return;

    cJSON *outer = cJSON_Parse(line);
    if (!outer) return;
    cJSON *delta = NULL;
    cJSON *jet = cJSON_GetObjectItem(outer, "event_type");
    int event_type = (jet && cJSON_IsNumber(jet)) ? jet->valueint : -1;
    cJSON *jed = cJSON_GetObjectItem(outer, "event_data");
    cJSON *inner = NULL;
    bool inner_owned = false;
    if (jed && cJSON_IsString(jed) && jed->valuestring && jed->valuestring[0]) {
        inner = cJSON_Parse(jed->valuestring);
        inner_owned = true;
    } else if (jed && cJSON_IsObject(jed)) {
        inner = jed;
    }

    if (event_type == 2003) {
        s_sse.done = true;
    } else if (event_type == 2005) {
        cJSON *jcode = inner ? cJSON_GetObjectItem(inner, "code") : NULL;
        cJSON *jmsg = inner ? cJSON_GetObjectItem(inner, "message") : NULL;
        cJSON *jdetail = inner ? cJSON_GetObjectItem(inner, "error_detail") : NULL;
        int code = (jcode && cJSON_IsNumber(jcode)) ? jcode->valueint : -1;
        const char *msg = (jmsg && cJSON_IsString(jmsg)) ? jmsg->valuestring : "stream error";
        if (jdetail && cJSON_IsObject(jdetail)) {
            cJSON *dm = cJSON_GetObjectItem(jdetail, "message");
            if (dm && cJSON_IsString(dm)) msg = dm->valuestring;
        }
        s_sse.error_code = code;
        copy_str(s_sse.error_msg, sizeof(s_sse.error_msg), msg);
    } else if (event_type == 2001 && inner) {
        cJSON *jmsg = cJSON_GetObjectItem(inner, "message");
        const char *cid = server_id(inner, "conversation_id");
        if (!cid) cid = server_id(jmsg, "conversation_id");
        if (cid) copy_str(s_sse.reply.conversation_id, AGENT_ID_SIZE, cid);
        if (cJSON_IsObject(jmsg) && !user_message(jmsg) && !user_message(inner)) {
            cJSON *jct = cJSON_GetObjectItem(jmsg, "content_type");
            int ct = (jct && cJSON_IsNumber(jct)) ? jct->valueint : 0;
            bool answer = ct == 10000 || ct == 2001 || ct == 2071;
            if (answer) observe_answer(inner, jmsg);
            cJSON *jcontent = cJSON_GetObjectItem(jmsg, "content");
            cJSON *content = NULL;
            bool content_owned = false;
            if (jcontent && cJSON_IsString(jcontent) && jcontent->valuestring && jcontent->valuestring[0]) {
                content = cJSON_Parse(jcontent->valuestring);
                content_owned = true;
            } else if (jcontent && cJSON_IsObject(jcontent)) {
                content = jcontent;
            }
            if (content && cJSON_IsObject(content)) {
                cJSON *jtext = cJSON_GetObjectItem(content, "text");
                const char *text = (jtext && cJSON_IsString(jtext)) ? jtext->valuestring : "";
                /* 2008 with no reasoning_content is treated as thinking, not answer */
                if (answer && text && text[0]) {
                    delta = cJSON_DetachItemViaPointer(content, jtext);
                }
            }
            if (content_owned) cJSON_Delete(content);
        }
    }
    if (inner_owned) cJSON_Delete(inner);
    cJSON_Delete(outer);
    /* The callback may start a second TLS session. Only retain the text node. */
    if (delta) {
        if (current_reply() && !s_sse.reply.live_context) {
            s_sse.reply.live_context = &s_sse.routing;
        }
        s_sse.answer_chars += (int)strlen(delta->valuestring);
        if (!s_sse.delta_failed && !s_sse.delta_cb(delta->valuestring, s_sse.delta_ctx)) {
            s_sse.delta_failed = true;
        }
        cJSON_Delete(delta);
    }
}

static void sse_feed(const char *data, int len) {
    for (int i = 0; i < len; ++i) {
        char c = data[i];
        if (c == '\n') {
            s_sse.line[s_sse.line_len] = 0;
            if (!s_sse.oversized) process_sse_line(s_sse.line);
            s_sse.oversized = false;
            s_sse.line_len = 0;
        } else if (c != '\r') {
            if (s_sse.line_len + 1 < sizeof(s_sse.line)) {
                s_sse.line[s_sse.line_len++] = c;
            } else {
                s_sse.oversized = true;
            }
        }
    }
}

static esp_err_t http_event_handler(esp_http_client_event_t *evt) {
    char **body = evt->user_data;
    if (evt->event_id == HTTP_EVENT_HEADERS_SENT) {
        s_sse.delta_cb(NULL, s_sse.delta_ctx);
    }
    if ((evt->event_id == HTTP_EVENT_ON_HEADER || evt->event_id == HTTP_EVENT_ON_DATA)
            && body && *body) {
        /* HEADERS_SENT precedes the POST payload. The first response header
         * comes after it. This client cannot follow redirects or retry auth. */
        esp_http_client_set_post_field(evt->client, NULL, 0);
        esp_http_client_delete_header(evt->client, "Cookie");
        free(*body);
        *body = NULL;
        // The request buffers may have kept the first prewarm below
        // the heap threshold. Retry once, before answer text arrives.
        s_sse.delta_cb(NULL, s_sse.delta_ctx);
    }
    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->data && evt->data_len > 0) {
        sse_feed((const char *)evt->data, evt->data_len);
    }
    return ESP_OK;
}


/* The device worker owns this adapter until HTTPS and all callbacks finish. */
static bool chat(const agent_prompt_t *prompt, char out_id[AGENT_ID_SIZE],
                 agent_delta_fn emit, void *ctx)
{
    memset(&s_sse, 0, sizeof(s_sse));
    if (agent_valid_id(prompt->conversation_id) && strcmp(prompt->conversation_id, "0")) {
        copy_str(s_sse.reply.conversation_id, AGENT_ID_SIZE, prompt->conversation_id);
    }
    s_sse.delta_cb = emit;
    s_sse.delta_ctx = ctx;
    bool ok = false;
    char *body = malloc(BODY_CAP);
    char *work = malloc(WORK_CAP);
    if (!body || !work) {
        printf("[error] no memory for chat scratch\n");
        goto done;
    }
    int body_len = build_body(body, work, prompt->text, prompt->conversation_id,
                              s_sse.routing.query_local_id);
    if (body_len < 0) {
        printf("[error] 输入内容过长或 JSON 编码失败\n");
        goto done;
    }
    char *compact = realloc(body, (size_t)body_len + 1);
    if (compact) body = compact;
    size_t base = sizeof(ORIGIN) - 1;
    memcpy(work, ORIGIN, base);
    int plen = doubao_build_path(&s_params, body, now_ms(), work + base, WORK_CAP - base);
    if (plen < 0) {
        printf("[error] URL/a_bogus 生成失败\n");
        goto done;
    }
    char trace[160];
    uint32_t r1 = esp_random(), r2 = esp_random(), r3 = esp_random(), r4 = esp_random();
    snprintf(trace, sizeof(trace),
             "{\"trace_id\":\"%08lx%08lx\",\"span_id\":\"%08lx%08lx\"}",
             (unsigned long)r1, (unsigned long)r2, (unsigned long)r3, (unsigned long)r4);

    esp_http_client_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.url = work;
    cfg.method = HTTP_METHOD_POST;
    cfg.timeout_ms = 60000;
    cfg.buffer_size = 2048; /* sse_feed reassembles lines across reads. */
    /* Include the complete request line and Cookie. The fixed headers,
     * framing and X-Flow-Trace fit in the remaining 512 bytes. */
    cfg.buffer_size_tx = plen + strlen(DOUBAO_COOKIE) + strlen(DOUBAO_USER_AGENT) + 512;
    cfg.user_data = &body;
    cfg.event_handler = http_event_handler;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.disable_auto_redirect = true;
    cfg.max_authorization_retries = -1;

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    free(work); /* esp_http_client_init has copied the URL components. */
    work = NULL;
    if (!client) {
        printf("[error] esp_http_client_init failed\n");
        goto done;
    }
    if (esp_http_client_set_header(client, "Content-Type", "application/json") != ESP_OK ||
        esp_http_client_set_header(client, "Accept", "text/event-stream") != ESP_OK ||
        esp_http_client_set_header(client, "agw-js-conv", "str") != ESP_OK ||
        esp_http_client_set_header(client, "Cookie", DOUBAO_COOKIE) != ESP_OK ||
        esp_http_client_set_header(client, "Origin", ORIGIN) != ESP_OK ||
        esp_http_client_set_header(client, "Referer", ORIGIN "/chat/") != ESP_OK ||
        esp_http_client_set_header(client, "User-Agent", DOUBAO_USER_AGENT) != ESP_OK ||
        esp_http_client_set_header(client, "X-Flow-Trace", trace) != ESP_OK ||
        esp_http_client_set_post_field(client, body, body_len) != ESP_OK) {
        esp_http_client_cleanup(client);
        goto done;
    }

    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    if (err != ESP_OK || status != 200) {
        printf("[doubao] %s (status=%d)\n", esp_err_to_name(err), status);
        goto done;
    }
    if (s_sse.line_len && !s_sse.oversized) sse_feed("\n", 1);
    if (s_sse.error_code || !s_sse.answer_chars || s_sse.delta_failed) {
        printf("[doubao] chat failed (code=%d, done=%d)\n", s_sse.error_code, s_sse.done);
        goto done;
    }
    copy_str(out_id, AGENT_ID_SIZE, s_sse.reply.conversation_id);
    ok = true;
done:
    free(work);
    free(body);
    return ok;
}

static bool configured(void)
{
    return DOUBAO_COOKIE[0] && strcmp(DOUBAO_COOKIE, "COOKIE_HEADER") &&
           DOUBAO_DEVICE_ID[0] && DOUBAO_WEB_ID[0];
}

const agent_chat_t doubao_chat = {
    .name = "doubao", .persistent = true,
    .configured = configured,
    .default_id = DEFAULT_CONVERSATION_ID, .chat = chat, .current_reply = current_reply,
};

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <sys/time.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_random.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_http_client.h"
#include "esp_http_server.h"
#include "esp_sntp.h"
#include "cJSON.h"
#include "a_bogus.h"
#include "device_config.h"
#include "voice_engine.h"
#include "app_bridge.h"

static const char *TAG = "doubao";
static EventGroupHandle_t s_wifi_events;
#define WIFI_CONNECTED_BIT BIT0

static nvs_handle_t s_nvs;
static char s_cid[32];
static char s_line[4096];
static char s_ip[16];
static SemaphoreHandle_t s_chat_mutex = NULL;

static const doubao_params_t s_params = {
    .device_id = DOUBAO_DEVICE_ID,
    .web_id = DOUBAO_WEB_ID,
    .tea_uuid = DOUBAO_TEA_UUID,
    .web_tab_id = DOUBAO_WEB_TAB_ID,
    .fp = DOUBAO_FP,
    .ms_token = DOUBAO_MS_TOKEN,
    .user_agent = DOUBAO_USER_AGENT,
};

/* Chat scratch is allocated only while a text turn is running. Keeping it off
 * .bss leaves ~24 KiB more heap for the sequential voicegenie TLS sessions. */
typedef struct {
    char escaped[3072];
    char inner[3200];
    char inner_esc[6300];
    char body[7200];
    char path[2048];
    char url[2300];
} chat_scratch_t;

/* -------------------------------------------------------------------------- */
/* WiFi / time / NVS                                                          */
/* -------------------------------------------------------------------------- */
static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data) {
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        s_ip[0] = 0;
        xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT);
        printf("[wifi] disconnected, reconnecting...\n");
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)data;
        snprintf(s_ip, sizeof(s_ip), IPSTR, IP2STR(&event->ip_info.ip));
        printf("[wifi] got ip " IPSTR "\n", IP2STR(&event->ip_info.ip));
        xEventGroupSetBits(s_wifi_events, WIFI_CONNECTED_BIT);
    }
}

static void wifi_init_sta(void) {
    s_wifi_events = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL, NULL));
    wifi_config_t wc;
    memset(&wc, 0, sizeof(wc));
    snprintf((char *)wc.sta.ssid, sizeof(wc.sta.ssid), "%s", WIFI_SSID);
    snprintf((char *)wc.sta.password, sizeof(wc.sta.password), "%s", WIFI_PASSWORD);
    wc.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));
    ESP_ERROR_CHECK(esp_wifi_start());
    printf("[wifi] connecting to %s ...\n", WIFI_SSID);
    xEventGroupWaitBits(s_wifi_events, WIFI_CONNECTED_BIT, pdFALSE, pdTRUE, pdMS_TO_TICKS(30000));
}

/* The browser virtual-audio UI needs the device reachable at its printed IP.
 * If the AP disappears or the station gets stuck, retry and finally reboot so
 * the user never has to power-cycle the board to recover /ws. */
static void wifi_watchdog_task(void *arg) {
    (void)arg;
    int offline_ticks = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(10000));
        if (s_ip[0]) {
            offline_ticks = 0;
            continue;
        }
        offline_ticks++;
        if (offline_ticks == 1 || offline_ticks % 3 == 0) {
            printf("[wifi] offline for %d s, reconnect attempt...\n", offline_ticks * 10);
        }
        esp_wifi_connect();
        if (offline_ticks >= 6) {
            printf("[wifi] still offline after 60 s, restarting ESP32\n");
            vTaskDelay(pdMS_TO_TICKS(100));
            esp_restart();
        }
    }
}

static void sync_time(void) {
    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "ntp.aliyun.com");
    esp_sntp_setservername(1, "ntp.tencent.com");
    esp_sntp_init();
    for (int i = 0; i < 150; ++i) {
        time_t now = time(NULL);
        if (now > 1700000000) break;
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    printf("[time] epoch=%ld (%04d-%02d-%02d %02d:%02d:%02d)\n", (long)now,
           tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
}

static void nvs_init_and_load(void) {
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
    ESP_ERROR_CHECK(nvs_open("doubao", NVS_READWRITE, &s_nvs));
    size_t len = sizeof(s_cid);
    if (nvs_get_str(s_nvs, "conv_id", s_cid, &len) != ESP_OK || s_cid[0] == 0) {
        snprintf(s_cid, sizeof(s_cid), "%s", DEFAULT_CONVERSATION_ID);
    }
}

static void save_cid(void) {
    nvs_set_str(s_nvs, "conv_id", s_cid);
    nvs_commit(s_nvs);
}

const char *app_doubao_current_conversation_id(void) {
    return s_cid;
}

void app_doubao_set_conversation_id(const char *cid) {
    if (!cid) return;
    size_t n = strlen(cid);
    if (n >= sizeof(s_cid)) return;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)cid[i];
        if (!(c >= '0' && c <= '9') && !(c >= 'a' && c <= 'z') &&
            !(c >= 'A' && c <= 'Z') && c != '_' && c != '-') return;
    }
    if (strcmp(s_cid, cid) != 0) {
        snprintf(s_cid, sizeof(s_cid), "%s", cid);
        save_cid();
    }
}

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

static int build_body(chat_scratch_t *w, const char *text, const char *cid) {
    bool need_create = (cid == NULL || cid[0] == 0 || strcmp(cid, "0") == 0);
    if (json_escape(text, w->escaped, sizeof(w->escaped)) < 0) return -1;
    int n = snprintf(w->inner, sizeof(w->inner), "{\"text\":\"%s\"}", w->escaped);
    if (n < 0 || (size_t)n >= sizeof(w->inner)) return -1;
    if (json_escape(w->inner, w->inner_esc, sizeof(w->inner_esc)) < 0) return -1;
    char uuid[37], local_id[40];
    gen_uuid(uuid);
    uint32_t r1 = esp_random() % 100000000u;
    uint32_t r2 = esp_random() % 100000000u;
    snprintf(local_id, sizeof(local_id), "local_%08u%08u", (unsigned)r1, (unsigned)r2);
    n = snprintf(w->body, sizeof(w->body),
        "{\"bot_id\":\"7338286299411103781\","
        "\"completion_option\":{\"is_regen\":false,\"with_suggest\":false,\"need_create_conversation\":%s,"
        "\"launch_stage\":1,\"use_auto_cot\":false,\"use_deep_think\":false},"
        "\"conversation_id\":\"%s\",\"local_conversation_id\":\"%s\",\"local_message_id\":\"%s\","
        "\"messages\":[{\"content\":\"%s\",\"content_type\":2001,\"attachments\":[],\"references\":[]}],"
        "\"ext\":{\"fp\":\"%s\"}}",
        need_create ? "true" : "false", need_create ? "0" : cid, local_id, uuid, w->inner_esc, DOUBAO_FP);
    if (n < 0 || (size_t)n >= sizeof(w->body)) return -1;
    return n;
}

/* -------------------------------------------------------------------------- */
/* SSE parsing (streaming line by line inside the HTTP data callback)         */
/* -------------------------------------------------------------------------- */
typedef struct {
    char line[4096];
    size_t line_len;
    char conversation_id[32];
    int error_code;
    char error_msg[160];
    int answer_chars;
    bool done;
    char *answer_buf;
    size_t answer_cap;
    size_t answer_len;
    bool answer_truncated;
    app_chat_delta_cb_t delta_cb;
    void *delta_ctx;
    bool delta_failed;
} sse_ctx_t;

static sse_ctx_t s_sse;

static void copy_str(char *dst, size_t dstsz, const char *src) {
    if (!src) src = "";
    snprintf(dst, dstsz, "%s", src);
}

static void process_sse_line(const char *line) {
    while (*line == ' ') line++;
    if (strncmp(line, "data:", 5) != 0) return;
    line += 5;
    while (*line == ' ') line++;
    if (!*line || strcmp(line, "[DONE]") == 0) return;

    cJSON *outer = cJSON_Parse(line);
    if (!outer) return;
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
        cJSON *jcid = cJSON_GetObjectItem(inner, "conversation_id");
        if (jcid && cJSON_IsString(jcid) && jcid->valuestring[0] && strcmp(jcid->valuestring, "0") != 0) {
            copy_str(s_sse.conversation_id, sizeof(s_sse.conversation_id), jcid->valuestring);
        }
        cJSON *jmsg = cJSON_GetObjectItem(inner, "message");
        if (jmsg && cJSON_IsObject(jmsg)) {
            cJSON *jct = cJSON_GetObjectItem(jmsg, "content_type");
            int ct = (jct && cJSON_IsNumber(jct)) ? jct->valueint : 0;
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
                if ((ct == 10000 || ct == 2001 || ct == 2071) && text && text[0]) {
                    printf("%s", text);
                    fflush(stdout);
                    s_sse.answer_chars += (int)strlen(text);
                    if (s_sse.delta_cb) {
                        if (!s_sse.delta_failed && !s_sse.delta_cb(text, s_sse.delta_ctx)) {
                            s_sse.delta_failed = true;
                        }
                    } else if (s_sse.answer_buf && s_sse.answer_cap > 1 &&
                        s_sse.answer_len < s_sse.answer_cap - 1) {
                        size_t room = s_sse.answer_cap - 1 - s_sse.answer_len;
                        size_t add = strlen(text);
                        if (add > room) {
                            add = room;
                            s_sse.answer_truncated = true;
                        }
                        memcpy(s_sse.answer_buf + s_sse.answer_len, text, add);
                        s_sse.answer_len += add;
                        s_sse.answer_buf[s_sse.answer_len] = '\0';
                    }
                }
            }
            if (content_owned) cJSON_Delete(content);
        }
    }
    if (inner_owned) cJSON_Delete(inner);
    cJSON_Delete(outer);
}

static void sse_feed(const char *data, int len) {
    for (int i = 0; i < len; ++i) {
        char c = data[i];
        if (c == '\n') {
            s_sse.line[s_sse.line_len] = 0;
            process_sse_line(s_sse.line);
            s_sse.line_len = 0;
        } else if (c != '\r') {
            if (s_sse.line_len + 1 < sizeof(s_sse.line)) {
                s_sse.line[s_sse.line_len++] = c;
            } else {
                s_sse.line_len = 0; /* drop oversized line */
            }
        }
    }
}

static esp_err_t http_event_handler(esp_http_client_event_t *evt) {
    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->data && evt->data_len > 0) {
        sse_feed((const char *)evt->data, evt->data_len);
    }
    return ESP_OK;
}

/* Remove a UTF-8 code point that was cut at the end of a fixed answer buffer. */
static void trim_partial_utf8(char *buf, size_t *len) {
    size_t n = *len;
    if (n == 0) return;
    size_t i = n;
    while (i > 0 && ((unsigned char)buf[i - 1] & 0xC0u) == 0x80u) i--;
    if (i == 0) {
        *len = 0;
        buf[0] = '\0';
        return;
    }
    unsigned char lead = (unsigned char)buf[i - 1];
    size_t expected = 1;
    if ((lead & 0xE0u) == 0xC0u) expected = 2;
    else if ((lead & 0xF0u) == 0xE0u) expected = 3;
    else if ((lead & 0xF8u) == 0xF0u) expected = 4;
    if (n - (i - 1) < expected) {
        n = i - 1;
        buf[n] = '\0';
        *len = n;
    }
}

/* returns true if an answer/error response was received */
static bool chat_once_ex(const char *text, char *answer, size_t answer_cap, size_t *answer_len,
                         app_chat_delta_cb_t delta_cb, void *delta_ctx) {
    if (answer_len) *answer_len = 0;
    if (answer && answer_cap) answer[0] = '\0';
    if (s_chat_mutex) xSemaphoreTake(s_chat_mutex, portMAX_DELAY);
    memset(&s_sse, 0, sizeof(s_sse));
    s_sse.answer_buf = answer;
    s_sse.answer_cap = answer && answer_cap ? answer_cap : 0;
    s_sse.delta_cb = delta_cb;
    s_sse.delta_ctx = delta_ctx;
    bool ok = false;
    chat_scratch_t *w = calloc(1, sizeof(*w));
    if (!w) {
        printf("[error] no memory for chat scratch\n");
        goto done;
    }
    if (build_body(w, text, s_cid) < 0) {
        printf("[error] 输入内容过长或 JSON 编码失败\n");
        goto done;
    }
    uint64_t tms = now_ms();
    int plen = doubao_build_path(&s_params, w->body, tms, w->path, sizeof(w->path));
    if (plen < 0) {
        printf("[error] URL/a_bogus 生成失败\n");
        goto done;
    }
    snprintf(w->url, sizeof(w->url), "https://www.doubao.com%s", w->path);
    char trace[160];
    uint32_t r1 = esp_random(), r2 = esp_random(), r3 = esp_random(), r4 = esp_random();
    snprintf(trace, sizeof(trace),
             "{\"trace_id\":\"%08lx%08lx\",\"span_id\":\"%08lx%08lx\"}",
             (unsigned long)r1, (unsigned long)r2, (unsigned long)r3, (unsigned long)r4);

    esp_http_client_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.url = w->url;
    cfg.method = HTTP_METHOD_POST;
    cfg.timeout_ms = 60000;
    cfg.buffer_size = 8192;
    cfg.buffer_size_tx = 8192;
    cfg.event_handler = http_event_handler;
    cfg.skip_cert_common_name_check = true;

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        printf("[error] esp_http_client_init failed\n");
        goto done;
    }
    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_header(client, "Accept", "text/event-stream");
    esp_http_client_set_header(client, "agw-js-conv", "str");
    esp_http_client_set_header(client, "Cookie", DOUBAO_COOKIE);
    esp_http_client_set_header(client, "Origin", "https://www.doubao.com");
    esp_http_client_set_header(client, "Referer", "https://www.doubao.com/chat/");
    esp_http_client_set_header(client, "User-Agent", DOUBAO_USER_AGENT);
    esp_http_client_set_header(client, "X-Flow-Trace", trace);
    esp_http_client_set_post_field(client, w->body, (int)strlen(w->body));

    printf("[已发送，等待豆包回复...]\n");
    fflush(stdout);
    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

    if (err != ESP_OK) {
        printf("\n[http error] %s (status=%d)\n", esp_err_to_name(err), status);
        goto done;
    }
    if (status != 200) {
        printf("\n[http status] %d\n", status);
        goto done;
    }
    printf("\n");
    if (s_sse.error_code != 0) {
        printf("[doubao error] code=%d msg=%s\n", s_sse.error_code, s_sse.error_msg);
        goto done;
    }
    if (s_sse.conversation_id[0]) {
        copy_str(s_cid, sizeof(s_cid), s_sse.conversation_id);
        save_cid();
    }
    if (s_sse.answer_chars == 0 || s_sse.delta_failed) {
        printf("[warn] 未解析到回答文本 (done=%d)\n", s_sse.done ? 1 : 0);
        goto done;
    }
    if (answer_len) *answer_len = s_sse.answer_len;
    if (answer && answer_cap) trim_partial_utf8(answer, &s_sse.answer_len);
    if (answer_len) *answer_len = s_sse.answer_len;
    ok = true;
done:
    free(w);
    s_sse.answer_buf = NULL;
    s_sse.answer_cap = 0;
    if (s_chat_mutex) xSemaphoreGive(s_chat_mutex);
    return ok;
}

static bool chat_once(const char *text) {
    return chat_once_ex(text, NULL, 0, NULL, NULL, NULL);
}

bool app_doubao_chat_collect(const char *text, char *answer, size_t answer_cap, size_t *out_len) {
    return chat_once_ex(text, answer, answer_cap, out_len, NULL, NULL);
}

bool app_doubao_chat_stream(const char *text, app_chat_delta_cb_t cb, void *ctx) {
    if (!cb) return false;
    return chat_once_ex(text, NULL, 0, NULL, cb, ctx);
}

/* -------------------------------------------------------------------------- */
/* Console loop                                                               */
/* -------------------------------------------------------------------------- */
/* Return the byte length of the last UTF-8 codepoint in buf[0..n). */
static size_t utf8_last_len(const unsigned char *buf, size_t n) {
    size_t i = n - 1;
    while (i > 0 && (buf[i] & 0xC0) == 0x80) i--;
    return n - i;
}

/* Terminal cell width of one UTF-8 codepoint (0 = combining, 2 = wide/CJK). */
static int utf8_width(const unsigned char *p, size_t len) {
    uint32_t cp = 0;
    if (len == 1) cp = p[0];
    else if (len == 2) cp = ((uint32_t)(p[0] & 0x1F) << 6) | (p[1] & 0x3F);
    else if (len == 3) cp = ((uint32_t)(p[0] & 0x0F) << 12) | ((uint32_t)(p[1] & 0x3F) << 6) | (p[2] & 0x3F);
    else if (len == 4) cp = ((uint32_t)(p[0] & 0x07) << 18) | ((uint32_t)(p[1] & 0x3F) << 12) | ((uint32_t)(p[2] & 0x3F) << 6) | (p[3] & 0x3F);
    else return 1;
    if (cp == 0 || cp < 0x20 || (cp >= 0x7F && cp < 0xA0)) return 0;
    if ((cp >= 0x0300 && cp <= 0x036F) || (cp >= 0x1AB0 && cp <= 0x1AFF) ||
        (cp >= 0x1DC0 && cp <= 0x1DFF) || (cp >= 0x20D0 && cp <= 0x20FF) ||
        (cp >= 0xFE20 && cp <= 0xFE2F)) return 0;
    if ((cp >= 0x1100 && cp <= 0x115F) ||
        (cp >= 0x2E80 && cp <= 0xA4CF && cp != 0x303F) ||
        (cp >= 0xAC00 && cp <= 0xD7A3) ||
        (cp >= 0xF900 && cp <= 0xFAFF) ||
        (cp >= 0xFE10 && cp <= 0xFE19) ||
        (cp >= 0xFE30 && cp <= 0xFE6F) ||
        (cp >= 0xFF00 && cp <= 0xFF60) ||
        (cp >= 0xFFE0 && cp <= 0xFFE6) ||
        (cp >= 0x1F300 && cp <= 0x1FAFF) ||
        (cp >= 0x20000 && cp <= 0x3FFFD)) return 2;
    return 1;
}

static int read_line(char *buf, size_t cap) {
    /* fsync() after each write bypasses the USB Serial/JTAG line buffering so
     * the prompt and each typed byte are visible immediately. */
    static const char prompt[] = "你> ";
    write(STDOUT_FILENO, prompt, sizeof(prompt) - 1);
    fsync(STDOUT_FILENO);
    size_t n = 0;
    for (;;) {
        unsigned char uch = 0;
        ssize_t got = read(STDIN_FILENO, &uch, 1);
        if (got <= 0) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        int c = (int)uch;
        if (c == '\r' || c == '\n') {
            /* CR/LF leftovers after a line ending arrive as empty lines; do
             * not return early, otherwise the caller prints a second prompt. */
            if (n == 0) continue;
            write(STDOUT_FILENO, "\n", 1);
            fsync(STDOUT_FILENO);
            break;
        }
        if (c == 3 || c == 4) { /* ignore Ctrl-C / Ctrl-D */
            continue;
        }
        if (c == 8 || c == 127) {
            if (n > 0) {
                size_t clen = utf8_last_len((const unsigned char *)buf, n);
                n -= clen;
                int w = utf8_width((const unsigned char *)buf + n, clen);
                /* one backspace erases one terminal cell; CJK chars are 2 cells */
                for (int i = 0; i < w; ++i) write(STDOUT_FILENO, "\b", 1);
                for (int i = 0; i < w; ++i) write(STDOUT_FILENO, " ", 1);
                for (int i = 0; i < w; ++i) write(STDOUT_FILENO, "\b", 1);
                fsync(STDOUT_FILENO);
            }
            continue;
        }
        if (c >= 32) {
            if (n + 1 < cap) {
                buf[n++] = (char)uch;
                write(STDOUT_FILENO, &uch, 1);
                fsync(STDOUT_FILENO);
            }
        }
    }
    buf[n] = 0;
    return (int)n;
}

void app_main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stdin, NULL, _IONBF, 0);
    esp_log_level_set("*", ESP_LOG_WARN);
    esp_log_level_set("voice", ESP_LOG_INFO);
    esp_log_level_set("voicegenie", ESP_LOG_INFO);
    printf("\n=== Doubao ESP32-C3 native direct chat ===\n");
    s_chat_mutex = xSemaphoreCreateMutex();
    nvs_init_and_load();
    wifi_init_sta();
    esp_wifi_set_ps(WIFI_PS_NONE);
    xTaskCreate(wifi_watchdog_task, "wifi_wd", 2048, NULL, 3, NULL);
    sync_time();
    if (voice_engine_init() == ESP_OK) {
        printf("[audio] voice bridge ready: ws://%s:8080/ws (TTS PCM mono S16LE, rate in speaking event)\n",
               s_ip[0] ? s_ip : "?");
    } else {
        printf("[audio] voice engine init failed\n");
    }
    if (s_cid[0]) printf("Doubao direct ready. conversation_id = %s\n", s_cid);
    else printf("Doubao direct ready. conversation_id = (new)\n");
    printf("输入内容回车发送；/new 开新对话；/id 显示会话 ID。\n");
    if (voice_engine_i2s_available()) {
        printf("/talk 开始板载麦克风语音对话（停顿自动结束）；/stop 提前结束采集。\n");
    } else {
        printf("板载 I2S 语音未启用；浏览器可打开 /ws 调试页使用麦克风/扬声器。\n");
    }
    printf("发送后请等待 5~10 秒，不要按停止按钮。\n");

    for (;;) {
        int n = read_line(s_line, sizeof(s_line));
        while (n > 0 && (s_line[n - 1] == ' ' || s_line[n - 1] == '\t')) s_line[--n] = 0;
        if (n == 0) continue;
        if (strcmp(s_line, "/new") == 0) {
            s_cid[0] = 0;
            save_cid();
            printf("[已开始新对话，下一条消息会创建新会话]\n");
            continue;
        }
        if (strcmp(s_line, "/id") == 0) {
            printf("%s\n", s_cid[0] ? s_cid : "(none)");
            continue;
        }
        if (strcmp(s_line, "/talk") == 0) {
            esp_err_t err = voice_engine_talk_i2s();
            if (err == ESP_ERR_NOT_SUPPORTED) {
                printf("[voice] 板载 I2S 未启用：请在 device_config.h 中设置 AUDIO_I2S_ENABLED 1 并核对接线宏。\n");
            } else if (err == ESP_ERR_INVALID_STATE) {
                printf("[voice] 上一轮语音对话仍在进行，请稍候。\n");
            } else if (err == ESP_OK) {
                printf("[voice] 开始采集，请说话；停顿后自动识别并播报回答。\n");
            } else {
                printf("[voice] 启动失败: %s\n", esp_err_to_name(err));
            }
            continue;
        }
        if (strcmp(s_line, "/stop") == 0) {
            voice_engine_stop();
            printf("[voice] 已请求结束本轮采集。\n");
            continue;
        }
        chat_once(s_line);
    }
}

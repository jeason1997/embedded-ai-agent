#include "frontends.h"
#include "runtime.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "esp_http_server.h"
#include "esp_timer.h"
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
static uint8_t rx[4096 + 1];
static int owner = -1;
static bool claimed;
static bool listening;
static bool overflow;

extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[] asm("_binary_index_html_end");

static esp_err_t index_page(httpd_req_t *req)
{
    size_t len = index_html_end - index_html_start;
    if (len && index_html_start[len - 1] == 0) len--;
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Content-Security-Policy",
        "default-src 'none'; script-src 'unsafe-inline'; style-src 'unsafe-inline'; "
        "connect-src 'self' ws:; img-src data:; base-uri 'none'; frame-ancestors 'none'");
    return httpd_resp_send(req, index_html_start, len);
}

/* Loop on partial TCP writes, including for JSON. All outgoing frames are
 * serialized with socket disposal. HTTPD config bounds socket send time. */
static bool write_all(int fd, const uint8_t *data, size_t len)
{
    while (len) {
        int n = send(fd, data, len, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        data += n;
        len -= n;
    }
    return true;
}

static bool send_frame(int fd, uint8_t opcode, const void *data, size_t len)
{
    if (fd < 0 || len > 65535) return false;
    uint8_t header[] = { 0x80 | opcode, len < 126 ? len : 126, len >> 8, len };
    if (write_all(fd, header, len < 126 ? 2 : 4) && write_all(fd, data, len)) return true;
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

static void capabilities(int fd)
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
    cJSON_AddBoolToObject(obj, "voice", chat && speech && a->speech->recognize && mic);
    cJSON_AddBoolToObject(obj, "tts", speech && a->speech->synthesize);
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
        if (kind == AGENT_SPEAKING) cJSON_AddNumberToObject(obj, "sample_rate", AGENT_OUTPUT_HZ);
    } else {
        cJSON_AddStringToObject(obj, "type", names[kind]);
        const char *key = kind == AGENT_ASSISTANT ? "conversation_id" :
                          kind == AGENT_ERROR ? "message" : "text";
        cJSON_AddStringToObject(obj, key, value);
    }
    return send_json(fd, obj);
}

static bool web_event(agent_event_t kind, const char *value, void *ctx)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    if (kind == AGENT_LISTENING) listening = true;
    bool ok = owner >= 0 && send_event(owner, kind, value);
    if (kind == AGENT_IDLE) {
        listening = false;
        claimed = false;
        owner = -1;
    }
    xSemaphoreGive(lock);
    return ok;
}

static bool play(const int16_t *pcm, size_t samples, void *ctx)
{
    while (samples) {
        size_t n = samples > 480 ? 480 : samples;
        xSemaphoreTake(lock, portMAX_DELAY);
        bool ok = send_frame(owner, HTTPD_WS_TYPE_BINARY, pcm, n * sizeof(*pcm));
        xSemaphoreGive(lock);
        if (!ok) return false;
        pcm += n;
        samples -= n;
        /* Pace at ~1.25x for bounded receiver buffering. */
        TickType_t delay = pdMS_TO_TICKS(n * 800 / AGENT_OUTPUT_HZ);
        vTaskDelay(delay ? delay : 1);
    }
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
    xSemaphoreGive(lock);
    return ok;
}

static const char *submit(int fd, const char *type, cJSON *cmd)
{
    if (claimed) return "设备正在处理上一轮请求";
    if (!strcmp(type, "new")) {
        if (!runtime_reset()) return "设备忙";
        send_event(fd, AGENT_IDLE, NULL);
        return NULL;
    }
    agent_request_t r = {0};
    if (!strcmp(type, "text")) r.action = AGENT_TEXT;
    else if (!strcmp(type, "start")) r.action = AGENT_VOICE;
    else if (!strcmp(type, "speak")) r.action = AGENT_SPEAK;
    else return "未知操作";
    cJSON *id = cJSON_GetObjectItemCaseSensitive(cmd, "conversation_id");
    cJSON *image = cJSON_GetObjectItemCaseSensitive(cmd, "image_url");
    cJSON *tts = cJSON_GetObjectItemCaseSensitive(cmd, "tts");
    if ((id && !cJSON_IsString(id)) || (image && !cJSON_IsString(image)) ||
        (tts && !cJSON_IsBool(tts))) return "参数格式错误";
    r.prompt.conversation_id = cJSON_GetStringValue(id);
    r.prompt.image_url = cJSON_GetStringValue(image);
    r.prompt.text = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(cmd, "text"));
    const agent_speech_t *speech = runtime_agent()->speech;
    r.tts = tts ? cJSON_IsTrue(tts) : agent_has_speech(runtime_agent()) && speech->synthesize;
    const agent_frontend_t web = { .event = web_event, .play = play, .capture = capture };
    const char *err = runtime_submit(&r, &web);
    if (!err) {
        claimed = true;
        owner = fd;
        overflow = false;
        listening = false;
        if (mic) xStreamBufferReset(mic);
    }
    return err;
}

static void handle_command(int fd, const char *json)
{
    cJSON *cmd = cJSON_ParseWithOpts(json, NULL, true);
    const char *type = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(cmd, "type"));
    if (type && !strcmp(type, "capabilities")) {
        capabilities(fd);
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

static void socket_closed(httpd_handle_t server, int fd)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    if (fd == owner) {
        owner = -1;
        listening = false;
    }
    close(fd);
    xSemaphoreGive(lock);
}

static esp_err_t websocket(httpd_req_t *req)
{
    int fd = httpd_req_to_sockfd(req);
    if (req->method == HTTP_GET) {
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        return ESP_OK;
    }
    httpd_ws_frame_t packet = {0};
    esp_err_t err = httpd_ws_recv_frame(req, &packet, 0);
    if (err != ESP_OK) return err;
    if (packet.len >= sizeof(rx) || !packet.final) return ESP_ERR_INVALID_SIZE;
    if (packet.len) {
        packet.payload = rx;
        err = httpd_ws_recv_frame(req, &packet, packet.len);
        if (err != ESP_OK) return err;
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    if (packet.type == HTTPD_WS_TYPE_TEXT) {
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
    return err;
}

esp_err_t web_start(void)
{
    lock = xSemaphoreCreateMutex();
    if (!lock) return ESP_ERR_NO_MEM;
    const agent_speech_t *speech = runtime_agent()->speech;
    if (agent_has_chat(runtime_agent()) && agent_has_speech(runtime_agent()) && speech->recognize) {
        mic = xStreamBufferCreate(32768, 1);
        if (!mic) return ESP_ERR_NO_MEM;
    }
    httpd_handle_t server;
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = 8080;
    cfg.stack_size = 8192;
    cfg.lru_purge_enable = true;
    cfg.max_open_sockets = 4;
    cfg.close_fn = socket_closed;
    esp_err_t err = httpd_start(&server, &cfg);
    if (err != ESP_OK) return err;
    const httpd_uri_t routes[] = {
        { .uri = "/ws", .method = HTTP_GET, .handler = websocket,
          .is_websocket = true, .handle_ws_control_frames = true },
        { .uri = "/", .method = HTTP_GET, .handler = index_page },
        { .uri = "/index.html", .method = HTTP_GET, .handler = index_page },
    };
    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); ++i) {
        err = httpd_register_uri_handler(server, &routes[i]);
        if (err != ESP_OK) {
            httpd_stop(server);
            break;
        }
    }
    return err;
}

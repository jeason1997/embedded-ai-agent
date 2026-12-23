#include "compatible.h"
#include "compatible_wire.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "device_config.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_random.h"

#if AGENT_PROVIDER_QWEN
#ifndef QWEN_API_KEY
#define QWEN_API_KEY ""
#endif
#ifndef QWEN_MODEL
#define QWEN_MODEL "qwen3-vl-plus"
#endif
#ifndef QWEN_IMAGE_ENABLED
#define QWEN_IMAGE_ENABLED 1
#endif
#ifndef QWEN_WORKSPACE_ID
#define QWEN_WORKSPACE_ID ""
#endif
#define PROVIDER_NAME "qwen"
#define API_KEY QWEN_API_KEY
#define MODEL QWEN_MODEL
#define SUPPORTS_IMAGE QWEN_IMAGE_ENABLED
#define QWEN_PATH "/compatible-mode/v1/chat/completions"
static const bool is_qwen = true;
static const char *endpoint(void)
{
    if (!QWEN_WORKSPACE_ID[0]) return "https://dashscope.aliyuncs.com" QWEN_PATH;
    /* Workspace IDs form one DNS label in the Beijing service domain. */
    if (strspn(QWEN_WORKSPACE_ID, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-")
        != strlen(QWEN_WORKSPACE_ID)) return NULL;
    return "https://" QWEN_WORKSPACE_ID ".cn-beijing.maas.aliyuncs.com" QWEN_PATH;
}
#elif AGENT_PROVIDER_DEEPSEEK
#ifndef DEEPSEEK_API_KEY
#define DEEPSEEK_API_KEY ""
#endif
#ifndef DEEPSEEK_MODEL
#define DEEPSEEK_MODEL "deepseek-flash"
#endif
#define PROVIDER_NAME "deepseek"
#define API_KEY DEEPSEEK_API_KEY
#define MODEL DEEPSEEK_MODEL
#define SUPPORTS_IMAGE false
static const bool is_qwen = false;
static const char *endpoint(void)
{
    return "https://api.deepseek.com/chat/completions";
}
#else
#error "Select a Chat Completions provider"
#endif

/* Only the device's exclusive turn worker may access the active conversation. */
static compatible_history_t history;

static bool configured(void)
{
    return endpoint() && API_KEY[0] && !strpbrk(API_KEY, " \t\r\n") && MODEL[0];
}

static esp_err_t on_http(esp_http_client_event_t *event)
{
    if (event->event_id == HTTP_EVENT_HEADERS_SENT) {
        compatible_stream_t *stream = event->user_data;
        stream->emit(NULL, stream->ctx);
    }
    if (event->event_id == HTTP_EVENT_ON_DATA && event->data_len > 0 &&
        esp_http_client_get_status_code(event->client) == 200) {
        compatible_feed(event->user_data, event->data, event->data_len);
    }
    return ESP_OK;
}

static bool post_chat(const char *body, compatible_stream_t *stream)
{
    const esp_http_client_config_t config = {
        .url = endpoint(),
        .method = HTTP_METHOD_POST,
        .timeout_ms = 60000,
        .buffer_size = 2048,
        .buffer_size_tx = 1024,
        .disable_auto_redirect = true,
        .max_authorization_retries = -1,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .event_handler = on_http,
        .user_data = stream,
    };
    if (!configured()) {
        ESP_LOGE(PROVIDER_NAME, "Check the provider settings in device_config.h");
        return false;
    }
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) return false;
    esp_err_t err = esp_http_client_set_header(client, "Authorization", "Bearer " API_KEY);
    if (err == ESP_OK) err = esp_http_client_set_header(client, "Content-Type", "application/json");
    if (err == ESP_OK) err = esp_http_client_set_header(client, "Accept", "text/event-stream");
    if (err == ESP_OK) err = esp_http_client_set_post_field(client, body, (int)strlen(body));
    if (err == ESP_OK) err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    if (err != ESP_OK || status != 200) {
        ESP_LOGE(PROVIDER_NAME, "Request failed (HTTP %d, %s)", status, esp_err_to_name(err));
        return false;
    }
    if (!compatible_complete(stream)) {
        ESP_LOGE(PROVIDER_NAME, "Chat stream was rejected or incomplete");
        return false;
    }
    return true;
}

static bool chat(const agent_prompt_t *prompt, char out_id[AGENT_ID_SIZE],
                 agent_delta_fn emit, void *ctx)
{
    if (!SUPPORTS_IMAGE && prompt->image_url && *prompt->image_url) return false;
    char *body = compatible_request(prompt, &history, MODEL, is_qwen);
    if (!body) return false;
    compatible_stream_t *stream = calloc(1, sizeof(*stream));
    if (!stream) {
        cJSON_free(body);
        return false;
    }
    stream->emit = emit;
    stream->ctx = ctx;
    bool ok = post_chat(body, stream);
    cJSON_free(body);
    if (ok) {
        /* A stale ID after reboot or a session switch has no local context.
         * Assign a fresh ID so clients can distinguish it from a resumption. */
        if (history.id[0] && !strcmp(history.id, prompt->conversation_id)) {
            memcpy(out_id, history.id, sizeof(history.id));
        } else {
            snprintf(out_id, AGENT_ID_SIZE, PROVIDER_NAME "-%08lx%08lx%08lx",
                     (unsigned long)esp_random(), (unsigned long)esp_random(),
                     (unsigned long)esp_random());
        }
        compatible_commit(&history, out_id, prompt->text, stream);
    }
    free(stream);
    return ok;
}

const agent_chat_t compatible_chat = {
    .name = PROVIDER_NAME,
    .configured = configured,
    .image = SUPPORTS_IMAGE,
    .persistent = false,
    .default_id = "",
    .chat = chat,
};

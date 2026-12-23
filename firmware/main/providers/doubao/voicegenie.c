#include "voicegenie.h"

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_crt_bundle.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_transport_ssl.h"
#include "esp_transport_ws.h"
#include "lwip/sockets.h"
#include "lwip/tcp.h"
#include "sdkconfig.h"

static const char *TAG = "voicegenie";

/* Implemented by tcp_transport/transport.c; not exported in the public header
 * on IDF v5.3, but used here only to set TCP_NODELAY on the live socket. */
int esp_transport_get_socket(esp_transport_handle_t t);

#ifndef CONFIG_WS_BUFFER_SIZE
#define CONFIG_WS_BUFFER_SIZE 8192
#endif

#define VG_RX_BUFFER_SIZE 4096
#define VG_RX_MAX_SIZE 32768
#define VG_TX_BUFFER_SIZE 2048
#define VG_PING_INTERVAL_MS 6000

struct voicegenie_client {
    esp_transport_handle_t tls;
    esp_transport_handle_t ws;
    uint8_t *rx;
    size_t rx_cap;
    uint8_t *tx;
    size_t tx_cap;
    char task_id[VG_WIRE_TASK_ID_MAX];
    uint64_t seq_id;
    int64_t last_tx_ms;
    bool connected;
};

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

voicegenie_client_t *vg_client_create(void)
{
    voicegenie_client_t *client = calloc(1, sizeof(*client));
    if (!client) {
        return NULL;
    }
    client->rx = malloc(VG_RX_BUFFER_SIZE);
    client->rx_cap = VG_RX_BUFFER_SIZE;
    client->tx = malloc(VG_TX_BUFFER_SIZE);
    client->tx_cap = VG_TX_BUFFER_SIZE;
    client->seq_id = 1;
    if (!client->rx || !client->tx) {
        free(client->rx);
        free(client->tx);
        free(client);
        return NULL;
    }
    return client;
}

void vg_client_destroy(voicegenie_client_t *client)
{
    if (!client) {
        return;
    }
    vg_disconnect(client);
    free(client->rx);
    free(client->tx);
    free(client);
}

void vg_disconnect(voicegenie_client_t *client)
{
    if (!client) {
        return;
    }
    if (client->ws) {
        esp_transport_close(client->ws);
        esp_transport_destroy(client->ws);
        client->ws = NULL;
    }
    if (client->tls) {
        esp_transport_destroy(client->tls);
        client->tls = NULL;
    }
    client->connected = false;
}

esp_err_t vg_connect(voicegenie_client_t *client, const voicegenie_connect_params_t *params,
                     int timeout_ms)
{
    if (!client || !params || !params->cookie || !params->cookie[0]) {
        return ESP_ERR_INVALID_ARG;
    }
    if (client->ws) {
        vg_disconnect(client);
    }
    if (CONFIG_WS_BUFFER_SIZE < 6144) {
        ESP_LOGE(TAG, "CONFIG_WS_BUFFER_SIZE is too small for the Cookie header");
        return ESP_ERR_INVALID_SIZE;
    }

    const char *web_id = params->web_id ? params->web_id : "";
    const char *tea_uuid = (params->tea_uuid && params->tea_uuid[0]) ? params->tea_uuid : web_id;
    const char *web_tab = params->web_tab_id ? params->web_tab_id : "";
    const char *ua = (params->user_agent && params->user_agent[0])
                         ? params->user_agent
                         : "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 Chrome/135.0.0.0 Safari/537.36";

    char path[640];
    int path_len = snprintf(
        path, sizeof(path),
        "/api/v2/sami/voicegenie?api_app_key=%s&namespace=%s&version_code=20800&language=zh"
        "&device_platform=web&pkg_type=release_version&pc_version=3.51.0&region=CN&sys_region=CN"
        "&samantha_web=1&use-olympus-account=1&doubao_device_platform=web&aid=497858&os=windows"
        "&real_aid=497858&doubao_pc_version=3.51.0&web_id=%s&tea_uuid=%s&web_platform=browser"
        "&web_tab_id=%s",
        VG_APPKEY, VG_NAMESPACE, web_id, tea_uuid, web_tab);
    if (path_len < 0 || (size_t)path_len >= sizeof(path)) {
        return ESP_ERR_INVALID_SIZE;
    }

    const char *cookie_prefix = "Cookie: ";
    const char *cookie_suffix = "\r\nOrigin: https://www.doubao.com\r\n";
    size_t headers_size = strlen(cookie_prefix) + strlen(params->cookie) + strlen(cookie_suffix) + 1;
    char *headers = malloc(headers_size);
    if (!headers) {
        return ESP_ERR_NO_MEM;
    }
    snprintf(headers, headers_size, "%s%s%s", cookie_prefix, params->cookie, cookie_suffix);

    esp_transport_handle_t tls = esp_transport_ssl_init();
    if (!tls) {
        free(headers);
        return ESP_ERR_NO_MEM;
    }
    esp_transport_ssl_crt_bundle_attach(tls, esp_crt_bundle_attach);
    esp_transport_handle_t ws = esp_transport_ws_init(tls);
    if (!ws) {
        esp_transport_destroy(tls);
        free(headers);
        return ESP_ERR_NO_MEM;
    }

    esp_transport_ws_config_t cfg = {
        .ws_path = path,
        .user_agent = ua,
        .headers = headers,
        .propagate_control_frames = false,
    };
    esp_err_t err = esp_transport_ws_set_config(ws, &cfg);
    free(headers);
    if (err != ESP_OK) {
        esp_transport_destroy(ws);
        esp_transport_destroy(tls);
        return err;
    }

    client->tls = tls;
    client->ws = ws;
    ESP_LOGI(TAG, "connecting %s:%d (heap=%u)", VG_HOST, 443, (unsigned)esp_get_free_heap_size());
    int ret = esp_transport_connect(ws, VG_HOST, 443, timeout_ms);
    if (ret < 0) {
        int status = esp_transport_ws_get_upgrade_request_status(ws);
        ESP_LOGE(TAG, "voicegenie connect failed, upgrade HTTP status=%d", status);
        vg_disconnect(client);
        return ESP_FAIL;
    }
    client->connected = true;
    /*
     * Audio is sent as small ~730-byte TLS records every 20 ms. With Nagle
     * enabled, the final short segment can wait for a delayed ACK and cap the
     * uplink at ~12-16 KiB/s, which overflows the microphone stream buffer.
     */
    int sock = esp_transport_get_socket(ws);
    if (sock >= 0) {
        int one = 1;
        if (setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) != 0) {
            ESP_LOGW(TAG, "TCP_NODELAY failed (errno=%d)", errno);
        }
    }
    client->task_id[0] = '\0';
    client->seq_id = 1;
    client->last_tx_ms = now_ms();
    ESP_LOGI(TAG, "connected (heap=%u)", (unsigned)esp_get_free_heap_size());
    return ESP_OK;
}

static esp_err_t send_request(voicegenie_client_t *client, vg_wire_request_t *req)
{
    if (!client || !client->connected || !client->ws) {
        return ESP_ERR_INVALID_STATE;
    }
    req->appkey = VG_APPKEY;
    req->namespace_name = VG_NAMESPACE;
    if (!req->task_id && client->task_id[0]) {
        req->task_id = client->task_id;
    }
    size_t payload_len = req->payload ? strlen(req->payload) : 0;
    size_t need = req->data_len + payload_len + 1024;
    if (need < VG_TX_BUFFER_SIZE) need = VG_TX_BUFFER_SIZE;
    if (need > client->tx_cap) {
        uint8_t *grown = realloc(client->tx, need);
        if (!grown) return ESP_ERR_NO_MEM;
        client->tx = grown;
        client->tx_cap = need;
    }
    size_t len = vg_wire_encode_request(req, client->tx, client->tx_cap);
    if (!len) {
        return ESP_ERR_INVALID_SIZE;
    }
    int written = esp_transport_ws_send_raw(client->ws,
                                            WS_TRANSPORT_OPCODES_TEXT | WS_TRANSPORT_OPCODES_FIN,
                                            (const char *)client->tx, (int)len, 10000);
    if (written != (int)len) {
        ESP_LOGE(TAG, "send %s failed (%d/%u)", req->event, written, (unsigned)len);
        return ESP_FAIL;
    }
    client->last_tx_ms = now_ms();
    return ESP_OK;
}

esp_err_t vg_send_event(voicegenie_client_t *client, const char *event, const char *payload)
{
    if (!event) {
        return ESP_ERR_INVALID_ARG;
    }
    vg_wire_request_t req = {
        .event = event,
        .payload = payload,
    };
    return send_request(client, &req);
}

esp_err_t vg_send_task_request(voicegenie_client_t *client, const uint8_t *pcm, size_t len)
{
    if (!client || !pcm || !len) {
        return ESP_ERR_INVALID_ARG;
    }
    vg_wire_request_t req = {
        .event = "TaskRequest",
        .payload = NULL,
        .data = pcm,
        .data_len = len,
        .seq_id = client->seq_id,
        .has_seq_id = true,
    };
    esp_err_t err = send_request(client, &req);
    if (err == ESP_OK) {
        client->seq_id++;
    }
    return err;
}

const char *vg_task_id(const voicegenie_client_t *client)
{
    return client ? client->task_id : "";
}

static esp_err_t recv_message(voicegenie_client_t *client, int timeout_ms, size_t *message_len)
{
    if (!client || !client->ws) {
        return ESP_ERR_INVALID_STATE;
    }
    int64_t deadline = now_ms() + (timeout_ms > 0 ? timeout_ms : 0);
    size_t out_len = 0;
    bool have_message = false;
    bool first_frame = true;
    uint8_t drain[128];

    while (!have_message) {
        int64_t now = now_ms();
        int remaining = timeout_ms > 0 ? (int)(deadline - now) : 0;
        if (timeout_ms > 0 && remaining < 0) {
            remaining = 0;
        }
        int ready = esp_transport_poll_read(client->ws, remaining);
        if (ready == 0) {
            return ESP_ERR_TIMEOUT;
        }
        if (ready < 0) {
            return ESP_FAIL;
        }

        if (first_frame) {
            out_len = 0;
            first_frame = false;
        }

        int space = (int)(client->rx_cap - 1 - out_len);
        uint8_t *dst = space > 0 ? client->rx + out_len : drain;
        int want = space > 0 ? space : (int)sizeof(drain);
        int got = esp_transport_read(client->ws, (char *)dst, want, 1000);
        if (got < 0) {
            return ESP_FAIL;
        }
        if (got == 0) {
            /* A transport-level control frame was consumed internally. */
            if (timeout_ms == 0) {
                return ESP_ERR_TIMEOUT;
            }
            continue;
        }
        int frame_total = esp_transport_ws_get_read_payload_len(client->ws);
        bool fin = esp_transport_ws_get_fin_flag(client->ws);
        int opcode = (int)esp_transport_ws_get_read_opcode(client->ws);
        if (space > 0) {
            size_t keep = (size_t)got < (size_t)space ? (size_t)got : (size_t)space;
            out_len += keep;
        }
        int frame_got = got;

        /*
         * TextTTS may return a complete short sentence as one TTSResponse
         * (observed ~8.4 KiB Ogg in a single protobuf frame). Start small and
         * grow only for the frame actually being received; remain bounded so
         * a hostile/oversized frame degrades to a truncated drain rather than
         * exhausting the C3 heap.
         */
        size_t projected = out_len + (size_t)(frame_total - frame_got);
        if (projected + 1 > client->rx_cap && projected + 1 <= VG_RX_MAX_SIZE) {
            size_t new_cap = projected + 1;
            uint8_t *grown = realloc(client->rx, new_cap);
            if (!grown) {
                return ESP_ERR_NO_MEM;
            }
            client->rx = grown;
            client->rx_cap = new_cap;
        }

        while (frame_got < frame_total) {
            int remain = frame_total - frame_got;
            space = (int)(client->rx_cap - 1 - out_len);
            dst = space > 0 ? client->rx + out_len : drain;
            want = space > 0 ? space : (int)sizeof(drain);
            if (want > remain) {
                want = remain;
            }
            int more = esp_transport_read(client->ws, (char *)dst, want, 1000);
            /* A timeout mid-frame loses the transport's payload position.
             * Abort the turn instead of looping or splicing the next frame. */
            if (more <= 0) {
                return ESP_FAIL;
            }
            if (space > 0) {
                size_t keep = (size_t)more < (size_t)space ? (size_t)more : (size_t)space;
                out_len += keep;
            }
            frame_got += more;
        }
        if (fin) {
            have_message = true;
        } else if (opcode == WS_TRANSPORT_OPCODES_PING || opcode == WS_TRANSPORT_OPCODES_CLOSE) {
            continue;
        }
    }

    client->rx[out_len] = '\0';
    if (message_len) {
        *message_len = out_len;
    }
    return ESP_OK;
}

esp_err_t vg_poll(voicegenie_client_t *client, int timeout_ms, vg_wire_message_t *out)
{
    if (!client || !out) {
        return ESP_ERR_INVALID_ARG;
    }
    int64_t deadline = now_ms() + (timeout_ms > 0 ? timeout_ms : 0);
    for (;;) {
        int64_t now = now_ms();
        if (client->connected && client->task_id[0] &&
            now - client->last_tx_ms >= VG_PING_INTERVAL_MS) {
            (void)vg_send_event(client, "Ping", "{}");
        }
        int remaining = timeout_ms;
        if (timeout_ms > 0) {
            remaining = (int)(deadline - now);
            if (remaining < 0) {
                remaining = 0;
            }
        }
        int slice = timeout_ms == 0 ? 0 : (remaining > 500 ? 500 : remaining);
        size_t message_len = 0;
        esp_err_t err = recv_message(client, slice, &message_len);
        if (err == ESP_OK) {
            if (vg_wire_decode_response(client->rx, message_len, out) != 0) {
                ESP_LOGW(TAG, "malformed voicegenie response ignored");
                if (timeout_ms == 0) {
                    return ESP_ERR_TIMEOUT;
                }
                continue;
            }
            return ESP_OK;
        }
        if (err != ESP_ERR_TIMEOUT) {
            return err;
        }
        if (timeout_ms == 0 || now_ms() >= deadline) {
            return ESP_ERR_TIMEOUT;
        }
    }
}

esp_err_t vg_start_session(voicegenie_client_t *client, const char *session_json, int timeout_ms)
{
    if (!client || !session_json) {
        return ESP_ERR_INVALID_ARG;
    }
    client->task_id[0] = '\0';
    esp_err_t err = vg_send_event(client, "StartTask", "{}");
    if (err != ESP_OK) {
        return err;
    }
    int64_t deadline = now_ms() + timeout_ms;
    vg_wire_message_t msg;
    bool started = false;
    while (now_ms() < deadline && !started) {
        err = vg_poll(client, 500, &msg);
        if (err == ESP_ERR_TIMEOUT) {
            continue;
        }
        if (err != ESP_OK) {
            return err;
        }
        if (strcmp(msg.event, "TaskStarted") == 0) {
            if (!msg.task_id[0] || msg.status_code != VG_STATUS_OK) {
                ESP_LOGE(TAG, "TaskStarted failed: code=%ld text=%s", (long)msg.status_code, msg.status_text);
                return ESP_FAIL;
            }
            snprintf(client->task_id, sizeof(client->task_id), "%s", msg.task_id);
            started = true;
        } else if (strcmp(msg.event, "TaskFailed") == 0) {
            ESP_LOGE(TAG, "TaskFailed before start: code=%ld text=%s", (long)msg.status_code, msg.status_text);
            return ESP_FAIL;
        }
    }
    if (!started) {
        ESP_LOGE(TAG, "timeout waiting for TaskStarted");
        return ESP_ERR_TIMEOUT;
    }

    err = vg_send_event(client, "StartSession", session_json);
    if (err != ESP_OK) {
        return err;
    }
    deadline = now_ms() + timeout_ms;
    while (now_ms() < deadline) {
        err = vg_poll(client, 500, &msg);
        if (err == ESP_ERR_TIMEOUT) {
            continue;
        }
        if (err != ESP_OK) {
            return err;
        }
        if (strcmp(msg.event, "SessionStarted") == 0) {
            return msg.status_code == VG_STATUS_OK ? ESP_OK : ESP_FAIL;
        }
        if (strcmp(msg.event, "SessionFailed") == 0 || strcmp(msg.event, "TaskFailed") == 0) {
            ESP_LOGE(TAG, "%s: code=%ld text=%s", msg.event, (long)msg.status_code, msg.status_text);
            return ESP_FAIL;
        }
    }
    ESP_LOGE(TAG, "timeout waiting for SessionStarted");
    return ESP_ERR_TIMEOUT;
}

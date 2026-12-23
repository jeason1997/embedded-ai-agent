#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "voicegenie_wire.h"

#ifdef __cplusplus
extern "C" {
#endif

#define VG_HOST "frontier-audio-web-ws.doubao.com"
#define VG_APPKEY "GOqQpfo1fO7slHv8"
#define VG_NAMESPACE "VoiceGenie"
#define VG_STATUS_OK 20000000

typedef struct voicegenie_client voicegenie_client_t;

typedef struct {
    const char *cookie;
    const char *user_agent;
    const char *web_id;
    const char *tea_uuid;
    const char *web_tab_id;
} voicegenie_connect_params_t;

voicegenie_client_t *vg_client_create(void);
void vg_client_destroy(voicegenie_client_t *client);

esp_err_t vg_connect(voicegenie_client_t *client, const voicegenie_connect_params_t *params,
                     int timeout_ms);
void vg_disconnect(voicegenie_client_t *client);

/*
 * StartTask -> wait TaskStarted -> StartSession -> wait SessionStarted.
 * `session_json` is the JSON body for the StartSession event.
 */
esp_err_t vg_start_session(voicegenie_client_t *client, const char *session_json, int timeout_ms);

esp_err_t vg_send_event(voicegenie_client_t *client, const char *event, const char *payload);

/* TaskRequest carrying a raw PCM frame in protobuf field 7. */
esp_err_t vg_send_task_request(voicegenie_client_t *client, const uint8_t *pcm, size_t len);

/* Safe during synchronous playback. Only writes to the transport, never
 * reuses the receive buffer. A false return means the connection failed. */
bool vg_keepalive(voicegenie_client_t *client);

/*
 * Receive and decode the next WebSocketResponse. Returns ESP_ERR_TIMEOUT when
 * no event or audio chunk is available. Large TTSResponse audio is delivered
 * in order across successive polls; feed each data span to the same decoder.
 * Pointers in out are valid until the next poll. A timeout never discards
 * pending frame data.
 */
esp_err_t vg_poll(voicegenie_client_t *client, int timeout_ms, vg_wire_message_t *out);

const char *vg_task_id(const voicegenie_client_t *client);

#ifdef __cplusplus
}
#endif

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Minimal protobuf wire codec for Doubao voicegenie (data.speech.gateway).
 * This file intentionally has no ESP-IDF dependency so it can be covered by
 * host-side tests.
 *
 * WebSocketRequest fields:
 *   2 appkey, 3 namespace, 5 event, 6 payload (JSON string),
 *   7 data (binary audio), 8 task_id, 9 seq_id.
 *
 * WebSocketResponse fields:
 *   1 task_id, 2 message_id, 3 namespace, 4 event, 5 status_code,
 *   6 status_text, 7 payload (JSON string), 8 data (binary TTS/Ogg),
 *   9 seq_id, 10 session_id, 11 log_id.
 */

#define VG_WIRE_EVENT_MAX 32
#define VG_WIRE_TASK_ID_MAX 48
#define VG_WIRE_MESSAGE_ID_MAX 48
#define VG_WIRE_NAMESPACE_MAX 24
#define VG_WIRE_STATUS_TEXT_MAX 96

typedef struct {
    const char *appkey;
    const char *namespace_name;
    const char *event;
    const char *payload;       /* NULL is encoded as "{}" */
    const uint8_t *data;
    size_t data_len;
    const char *task_id;
    uint64_t seq_id;
    bool has_seq_id;
} vg_wire_request_t;

typedef struct {
    char task_id[VG_WIRE_TASK_ID_MAX];
    char message_id[VG_WIRE_MESSAGE_ID_MAX];
    char namespace_name[VG_WIRE_NAMESPACE_MAX];
    char event[VG_WIRE_EVENT_MAX];
    int32_t status_code;
    char status_text[VG_WIRE_STATUS_TEXT_MAX];
    const uint8_t *payload;
    size_t payload_len;
    const uint8_t *data;
    size_t data_len;
    uint64_t seq_id;
    bool has_seq_id;
    bool truncated;
} vg_wire_message_t;

/*
 * Encode one WebSocketRequest. Returns encoded length, or 0 if the output
 * buffer is too small / arguments are invalid.
 */
size_t vg_wire_encode_request(const vg_wire_request_t *req, uint8_t *out, size_t out_cap);

/*
 * Decode a WebSocketResponse. Pointers in `out` refer to `buf` and remain
 * valid only while `buf` is unchanged. Returns 0 on success (including a
 * truncated frame where all leading fields were still parsed) and -1 for a
 * malformed protobuf.
 */
int vg_wire_decode_response(const uint8_t *buf, size_t len, vg_wire_message_t *out);

#ifdef __cplusplus
}
#endif

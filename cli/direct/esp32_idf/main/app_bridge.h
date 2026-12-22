#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Text chat entry point implemented in app_main.c (reuses its a_bogus signing,
 * SSE parser and conversation_id persistence). It appends the assistant's
 * plain answer to `answer` (NUL terminated) without splitting a UTF-8 code
 * point. `out_len` may be NULL.
 */
bool app_doubao_chat_collect(const char *text, char *answer, size_t answer_cap, size_t *out_len);

/* Streaming chat: each answer text delta is delivered synchronously to cb as
 * soon as its SSE line is parsed. The caller's callback may split sentences
 * and run on-device TTS while the HTTP response is still arriving. Returning
 * false from cb stops further delivery to the callback (HTTP drain continues
 * so the connection/scratch buffers are released cleanly). */
typedef bool (*app_chat_delta_cb_t)(const char *delta, void *ctx);
bool app_doubao_chat_stream(const char *text, app_chat_delta_cb_t cb, void *ctx);

/* Conversation-id bridge used by the main web UI virtual microphone. It lets
 * the page select the same Doubao conversation for text and voice turns. */
const char *app_doubao_current_conversation_id(void);
void app_doubao_set_conversation_id(const char *cid);

#ifdef __cplusplus
}
#endif

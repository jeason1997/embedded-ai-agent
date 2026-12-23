#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "agent.h"

/* Chat Completions endpoints expect clients to supply previous messages.
 * Keep only a bounded text prefix on the device, never image URLs or keys. */
typedef struct {
    char user[769];
    char assistant[1537];
} compatible_turn_t;

typedef struct {
    char id[AGENT_ID_SIZE];
    compatible_turn_t turns[2];
    size_t count;
} compatible_history_t;

typedef struct {
    agent_delta_fn emit;
    void *ctx;
    char line[4096];
    size_t used;
    bool done;
    bool failed;
    bool full;
    compatible_turn_t turn;
    size_t saved;
} compatible_stream_t;

/* Create a request for one turn. The caller releases it with cJSON_free. */
char *compatible_request(const agent_prompt_t *prompt, const compatible_history_t *history,
                         const char *model, bool qwen);
void compatible_feed(compatible_stream_t *stream, const char *bytes, size_t len);
bool compatible_complete(compatible_stream_t *stream);
void compatible_commit(compatible_history_t *history, const char *id,
                       const char *question, compatible_stream_t *stream);

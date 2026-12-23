#pragma once

/* Short-lived routing data from this turn. Never stored in Flash or exposed
 * to a frontend. A later manual replay needs only the published IDs. */
typedef struct {
    char query_local_id[64];
    char local_id[96];
    char section[64];
    char unique_key[160];
    char chat_next[64];
} doubao_reply_context_t;

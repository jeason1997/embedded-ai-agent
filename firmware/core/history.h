#pragma once

#include "agent.h"

/* A dedicated, unencrypted NOR flash partition. Offsets are partition-relative.
 * The caller serializes all operations. The driver may release each buffer
 * immediately after its callback returns. */
#define HISTORY_SECTOR_SIZE 4096u
#define HISTORY_SIZE (1024u * 1024u)
#define HISTORY_TEXT_MAX (128u * 1024u)

typedef struct {
    bool (*read)(size_t offset, void *dst, size_t bytes);
    bool (*write)(size_t offset, const void *src, size_t bytes);
    bool (*erase)(size_t offset, size_t bytes);
} history_io_t;

typedef struct {
    uint32_t seq;
    char provider[32];
    char conversation_id[AGENT_ID_SIZE];
    char message_id[AGENT_ID_SIZE];
    char question_id[AGENT_ID_SIZE];
    uint32_t user_len;
    uint32_t answer_len;
} history_record_t;

/* Only a committed turn is visible. A failed append or commit abandons it. */
bool history_init(const history_io_t *io);
bool history_begin(const char *user);
bool history_append(const char *delta);
bool history_commit(const char *provider, const char *cid, const agent_speech_ref_t *ref);
void history_abort(void);
/* A pending writer is independent. Call history_abort first if it also
 * belongs to the room being deleted (its ID is not known until commit). */
bool history_remove(const char *provider, const char *cid);

/* Strictly before seq, or the newest record if before == 0. Read offsets
 * address the concatenated UTF-8 bytes of user and answer, without NULs. */
bool history_get(uint32_t before, history_record_t *out);
bool history_read(const history_record_t *record, size_t offset, void *dst, size_t len);

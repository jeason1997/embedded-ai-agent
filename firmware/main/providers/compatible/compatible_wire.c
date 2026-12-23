#include "compatible_wire.h"
#ifdef AGENT_LUA
#include "scripts.h"
#endif

#include <string.h>
#include "cJSON.h"

static cJSON *append_object(cJSON *array)
{
    cJSON *obj = cJSON_CreateObject();
    if (!cJSON_AddItemToArray(array, obj)) {
        cJSON_Delete(obj);
        return NULL;
    }
    return obj;
}

static bool add_message(cJSON *messages, const char *role, const char *text, const char *image)
{
    cJSON *msg = append_object(messages);
    if (!msg || !cJSON_AddStringToObject(msg, "role", role)) return false;
    if (!image || !*image) return cJSON_AddStringToObject(msg, "content", text) != NULL;

    /* The service fetches this URL. Never download or buffer image files here. */
    if (strncmp(image, "https://", 8) || !image[8] || strchr("/?#", image[8]) ||
        strpbrk(image, " \t\r\n")) return false;
    cJSON *parts = cJSON_AddArrayToObject(msg, "content");
    cJSON *photo = parts ? append_object(parts) : NULL;
    if (!photo || !cJSON_AddStringToObject(photo, "type", "image_url")) return false;
    cJSON *url = cJSON_AddObjectToObject(photo, "image_url");
    if (!url || !cJSON_AddStringToObject(url, "url", image)) return false;
    cJSON *caption = append_object(parts);
    return caption && cJSON_AddStringToObject(caption, "type", "text") &&
           cJSON_AddStringToObject(caption, "text", text);
}

char *compatible_request(const agent_prompt_t *prompt, const compatible_history_t *history,
                         const char *model, bool qwen)
{
    char *body = NULL;
    cJSON *root = cJSON_CreateObject();
    if (!root || !cJSON_AddStringToObject(root, "model", model) ||
        !cJSON_AddTrueToObject(root, "stream")) goto cleanup;
    if (qwen) {
        if (!cJSON_AddFalseToObject(root, "enable_thinking")) goto cleanup;
    } else {
        if (prompt->image_url && *prompt->image_url) goto cleanup;
        cJSON *thinking = cJSON_AddObjectToObject(root, "thinking");
        if (!thinking || !cJSON_AddStringToObject(thinking, "type", "disabled")) goto cleanup;
    }

    cJSON *messages = cJSON_AddArrayToObject(root, "messages");
    if (!messages) goto cleanup;
#ifdef AGENT_LUA
    // Stateless Chat Completions providers require their system role
    // in the request. No separate classification round trip.
    if (!add_message(messages, "system", script_identity(), NULL)) goto cleanup;
#endif
    if (history->id[0] && !strcmp(history->id, prompt->conversation_id)) {
        for (size_t i = 0; i < history->count; i++) {
            const compatible_turn_t *turn = &history->turns[i];
            if (!add_message(messages, "user", turn->user, NULL) ||
                !add_message(messages, "assistant", turn->assistant, NULL)) goto cleanup;
        }
    }
    if (!add_message(messages, "user", prompt->text, prompt->image_url)) goto cleanup;
    body = cJSON_PrintUnformatted(root);
cleanup:
    cJSON_Delete(root);
    return body;
}

/* Copy a UTF-8 prefix, backing up to the first byte of a split code point. */
static size_t copy_prefix(char *dst, size_t cap, const char *text)
{
    size_t len = strlen(text);
    if (len >= cap) {
        len = cap - 1;
        while (len && ((unsigned char)text[len] & 0xc0) == 0x80) --len;
    }
    memcpy(dst, text, len);
    dst[len] = '\0';
    return len;
}

static bool on_chunk(compatible_stream_t *stream, const cJSON *root)
{
    const cJSON *error = cJSON_GetObjectItemCaseSensitive(root, "error");
    if (error && !cJSON_IsNull(error)) return false;
    const cJSON *choices = cJSON_GetObjectItemCaseSensitive(root, "choices");
    if (!cJSON_IsArray(choices)) return false;
    const cJSON *first = cJSON_GetArrayItem(choices, 0);
    if (!first) return true; /* Optional usage-only event. */
    const cJSON *reason = cJSON_GetObjectItemCaseSensitive(first, "finish_reason");
    if (reason && !cJSON_IsNull(reason) &&
        (!cJSON_IsString(reason) || strcmp(reason->valuestring, "stop"))) return false;
    const cJSON *delta = cJSON_GetObjectItemCaseSensitive(first, "delta");
    if (!cJSON_IsObject(delta)) return cJSON_IsString(reason); /* stop without delta */
    const cJSON *text = cJSON_GetObjectItemCaseSensitive(delta, "content");
    if (!text || cJSON_IsNull(text)) return true; /* Ignore roles and reasoning. */
    if (!cJSON_IsString(text)) return false;
    const char *value = text->valuestring;
    if (!*value) return true;
    if (!stream->emit(value, stream->ctx)) return false;
    /* History limits never truncate the stream delivered to the frontend. */
    if (!stream->full) {
        size_t room = sizeof(stream->turn.assistant) - stream->saved;
        size_t copied = copy_prefix(stream->turn.assistant + stream->saved, room, value);
        stream->saved += copied;
        stream->full = value[copied] != '\0' || copied == room - 1;
    }
    return true;
}

/* Both endpoints use one JSON object per SSE data line. Parse only complete
 * lines so TCP/TLS fragmentation cannot split a JSON string or UTF-8 text. */
static bool on_line(compatible_stream_t *stream)
{
    stream->line[stream->used] = '\0';
    stream->used = 0;
    const char *line = stream->line;
    if (!strncmp(line, "event:", 6)) {
        line += 6;
        while (*line == ' ' || *line == '\t') line++;
        return strcmp(line, "error") != 0;
    }
    if (strncmp(line, "data:", 5)) return true; /* Blank line or keepalive. */
    line += 5;
    while (*line == ' ' || *line == '\t') line++;
    if (!strcmp(line, "[DONE]")) {
        stream->done = true;
        return true;
    }
    cJSON *chunk = cJSON_ParseWithOpts(line, NULL, true);
    bool ok = chunk && on_chunk(stream, chunk);
    cJSON_Delete(chunk);
    return ok;
}

void compatible_feed(compatible_stream_t *stream, const char *bytes, size_t len)
{
    for (size_t i = 0; i < len && !stream->failed && !stream->done; ++i) {
        char c = bytes[i];
        if (c == '\r' || c == '\n') {
            if (stream->used && !on_line(stream)) stream->failed = true;
        } else if (!c || stream->used + 1 >= sizeof(stream->line)) {
            stream->failed = true;
        } else {
            stream->line[stream->used++] = c;
        }
    }
}

bool compatible_complete(compatible_stream_t *stream)
{
    if (stream->used) compatible_feed(stream, "\n", 1);
    return stream->done && !stream->failed && stream->saved;
}

void compatible_commit(compatible_history_t *history, const char *id,
                       const char *question, compatible_stream_t *stream)
{
    if (strcmp(history->id, id)) {
        memset(history, 0, sizeof(*history));
        copy_prefix(history->id, sizeof(history->id), id);
    }
    if (history->count == sizeof(history->turns) / sizeof(history->turns[0])) {
        --history->count;
        memmove(history->turns, history->turns + 1, history->count * sizeof(compatible_turn_t));
    }
    copy_prefix(stream->turn.user, sizeof(stream->turn.user), question);
    history->turns[history->count++] = stream->turn;
}

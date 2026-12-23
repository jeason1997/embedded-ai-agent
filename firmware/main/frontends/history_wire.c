#include "history_wire.h"
#include "transcript.h"
#include "sentences.h"
#include <stdlib.h>
#include <string.h>

enum { ROOMS = 16, TURNS = 5, PAGE_BYTES = 16384, CHUNK = 768 };

typedef struct {
    int fd;
    uint32_t request_id;
    uint32_t next;
    bool (*send)(int, cJSON *);
} page_t;

static const char *str(const cJSON *obj, const char *key)
{
    return cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(obj, key));
}

static uint32_t number(const cJSON *obj, const char *key)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!cJSON_IsNumber(v) || !(v->valuedouble >= 1 && v->valuedouble <= UINT32_MAX)) return 0;
    return (uint32_t)v->valuedouble;
}

static cJSON *part(page_t *page, const char *kind)
{
    cJSON *obj = cJSON_CreateObject();
    if (obj && cJSON_AddStringToObject(obj, "type", "history") &&
        cJSON_AddNumberToObject(obj, "request_id", page->request_id) &&
        cJSON_AddStringToObject(obj, "part", kind)) return obj;
    cJSON_Delete(obj);
    return NULL;
}

static bool matches(const history_record_t *r, const char *provider, const char *cid)
{
    return !strcmp(r->conversation_id, cid) && !strcmp(r->provider, provider);
}

/* WebSocket text frames must be valid UTF-8. Repair only the outgoing
 * copy, keeping offsets byte-for-byte aligned with the original record. */
static size_t history_utf8(char *buf, size_t len, bool more)
{
    unsigned char *b = (unsigned char *)buf;
    size_t i = 0;
    while (i < len) {
        unsigned c = b[i];
        if (c && c < 0x80) {
            ++i;
            continue;
        }
        unsigned width = c < 0xc2 || c > 0xf4 ? 0 : c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
        if (width > len - i && more) break;
        bool valid = width && width <= len - i;
        for (unsigned j = 1; valid && j < width; ++j)
            valid = (b[i + j] & 0xc0) == 0x80;
        if (valid) {
            unsigned second = b[i + 1];
            valid = !(c == 0xe0 && second < 0xa0) && !(c == 0xed && second >= 0xa0) &&
                    !(c == 0xf0 && second < 0x90) && !(c == 0xf4 && second >= 0x90);
        }
        if (valid) i += width;
        else b[i++] = '?';
    }
    buf[i] = 0;
    return i;
}

static bool text(page_t *page, const history_record_t *r, const char *kind, size_t offset, size_t len)
{
    char buf[CHUNK + 1];
    while (len) {
        size_t n = len > CHUNK ? CHUNK : len;
        if (!transcript_read(r, offset, buf, n)) return false;
        n = history_utf8(buf, n, n < len);
        if (!n) return false;
        cJSON *obj = part(page, kind);
        if (!obj || !cJSON_AddStringToObject(obj, "text", buf)) {
            cJSON_Delete(obj);
            return false;
        }
        if (!page->send(page->fd, obj)) return false;
        len -= n;
        offset += n;
    }
    return true;
}

static bool messages(page_t *page, uint32_t before, const char *provider, const char *cid)
{
    history_record_t r;
    size_t count = 0, total = 0;
    uint32_t oldest = 0;
    while (transcript_get(before, &r)) {
        before = r.seq;
        if (!matches(&r, provider, cid)) continue;
        /* A single long answer is still sent in small, valid UTF-8 frames. */
        if (count >= TURNS || (count && total + r.user_len + r.answer_len > PAGE_BYTES)) {
            page->next = oldest;
            break;
        }
        cJSON *obj = part(page, "turn");
        if (!obj || !cJSON_AddNumberToObject(obj, "seq", r.seq) ||
            !cJSON_AddStringToObject(obj, "message_id", r.message_id) ||
            !cJSON_AddStringToObject(obj, "question_id", r.question_id)) {
            cJSON_Delete(obj);
            return false;
        }
        if (!page->send(page->fd, obj) || !text(page, &r, "user", 0, r.user_len) ||
            !text(page, &r, "assistant", r.user_len, r.answer_len)) return false;
        oldest = r.seq;
        total += r.user_len + r.answer_len;
        count++;
    }
    return true;
}

/* Only a short, temporary index of sequence numbers is needed. Sort by
 * latest turn, title by oldest retained question. Compare full IDs on hits. */
typedef struct { uint32_t hash, latest, first; } room_t;

static uint32_t hash_id(const char *s)
{
    uint32_t hash = 0;
    while (*s) hash = hash * 31 + (uint8_t)*s++;
    return hash;
}

static bool list_rooms(page_t *page, uint32_t before, room_t *rooms)
{
    unsigned count = 0;
    uint32_t cursor = 0;
    history_record_t r;
    while (transcript_get(cursor, &r)) {
        cursor = r.seq;
        uint32_t hash = hash_id(r.conversation_id);
        unsigned i = 0;
        for (; i < count; ++i) {
            if (rooms[i].hash != hash) continue;
            history_record_t other;
            if (!transcript_get(rooms[i].latest + 1, &other) || other.seq != rooms[i].latest)
                return false;
            if (matches(&other, r.provider, r.conversation_id)) break;
        }
        if (i == count) {
            if (count >= HISTORY_SIZE / HISTORY_SECTOR_SIZE) return false;
            rooms[count++] = (room_t){ .hash = hash, .latest = r.seq };
        }
        rooms[i].first = r.seq;
    }
    unsigned sent = 0;
    uint32_t last = 0;
    for (unsigned i = 0; i < count; ++i) {
        if (before && rooms[i].latest >= before) continue;
        if (sent == ROOMS) {
            page->next = last;
            break;
        }
        if (!transcript_get(rooms[i].first + 1, &r) || r.seq != rooms[i].first) return false;
        char buf[CHUNK + 1];
        size_t n = r.user_len < CHUNK ? r.user_len : CHUNK;
        if (!transcript_read(&r, 0, buf, n)) return false;
        history_utf8(buf, n, n < r.user_len);
        char *title = strchr(buf, '\n');
        if (!title) return false;
        ++title;
        if (strlen(title) > 112) title[utf8_complete_prefix(title, 112)] = 0;
        cJSON *obj = part(page, "room");
        if (!obj || !cJSON_AddStringToObject(obj, "provider", r.provider) ||
            !cJSON_AddStringToObject(obj, "conversation_id", r.conversation_id) ||
            !cJSON_AddStringToObject(obj, "title", title)) {
            cJSON_Delete(obj);
            return false;
        }
        if (!page->send(page->fd, obj)) return false;
        last = rooms[i].latest;
        sent++;
    }
    return true;
}

void history_command(int fd, const cJSON *request, bool (*send)(int, cJSON *))
{
    page_t page = { .fd = fd, .request_id = number(request, "request_id"), .send = send };
    const char *op = str(request, "op");
    const char *provider = str(request, "provider");
    const char *cid = str(request, "conversation_id");
    uint32_t before = number(request, "before");
    bool ok = false;
    if (op && page.request_id && transcript_ready()) {
        if (!strcmp(op, "list")) {
            room_t *rooms = malloc(sizeof(room_t) * (HISTORY_SIZE / HISTORY_SECTOR_SIZE));
            ok = rooms && list_rooms(&page, before, rooms);
            free(rooms);
        } else if (provider && *provider && agent_valid_id(cid) && *cid) {
            if (!strcmp(op, "read")) ok = messages(&page, before, provider, cid);
            if (!strcmp(op, "remove")) ok = transcript_remove(provider, cid);
        }
    }
    cJSON *end = part(&page, "end");
    if (!end) return;
    cJSON_AddBoolToObject(end, "ok", ok);
    cJSON_AddNumberToObject(end, "next_before", page.next);
    send(fd, end);
}

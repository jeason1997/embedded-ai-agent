#include "history_wire.h"
#include "sentences.h"
#include "transcript.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

/* Only replace the platform partition and socket, keeping the real log,
 * pagination, UTF-8 handling and JSON frame ownership on the host. */
static uint8_t flash[HISTORY_SIZE];
static bool ready;

static bool load(size_t offset, void *dst, size_t len)
{
    assert(offset < sizeof(flash) && len <= sizeof(flash) - offset);
    memcpy(dst, flash + offset, len);
    return true;
}

static bool store(size_t offset, const void *src, size_t len)
{
    assert(offset < sizeof(flash) && len <= sizeof(flash) - offset);
    const uint8_t *bytes = src;
    for (size_t i = 0; i < len; ++i) flash[offset + i] &= bytes[i];
    return true;
}

static bool erase(size_t offset, size_t len)
{
    assert(len == HISTORY_SECTOR_SIZE && offset % len == 0 && offset < sizeof(flash));
    memset(flash + offset, 0xff, len);
    return true;
}

static void reset(void)
{
    memset(flash, 0xff, sizeof(flash));
    const history_io_t io = {load, store, erase};
    ready = history_init(&io);
    assert(ready);
}

bool transcript_ready(void) { return ready; }
bool transcript_get(uint32_t before, history_record_t *record) { return history_get(before, record); }
bool transcript_read(const history_record_t *record, size_t offset, void *dst, size_t len)
{
    return history_read(record, offset, dst, len);
}
bool transcript_remove(const char *provider, const char *cid) { return history_remove(provider, cid); }

static void save(const char *provider, const char *cid, const char *user, const char *answer)
{
    agent_speech_ref_t ref = {.message_id = "9007199254740993", .question_id = "456"};
    strcpy(ref.conversation_id, cid);
    assert(history_begin(user) && history_append(answer));
    assert(history_commit(provider, cid, !strcmp(provider, "doubao") ? &ref : NULL));
}

static const char *str(const cJSON *obj, const char *key)
{
    const char *value = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(obj, key));
    assert(value);
    return value;
}

static uint32_t num(const cJSON *obj, const char *key)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    assert(cJSON_IsNumber(v) && v->valuedouble >= 0 && v->valuedouble <= UINT32_MAX);
    return (uint32_t)v->valuedouble;
}

static cJSON *frames;
static int count, fail_frame;
static bool capture(int fd, cJSON *obj)
{
    assert(fd == 7 && !strcmp(str(obj, "type"), "history") && num(obj, "request_id") == 123);
    char *wire = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    assert(wire);
    cJSON *copy = cJSON_Parse(wire);
    cJSON_free(wire);
    assert(copy && cJSON_AddItemToArray(frames, copy));
    return cJSON_GetArraySize(frames) != fail_frame;
}

static const cJSON *frame(int at, const char *kind)
{
    cJSON *item = cJSON_GetArrayItem(frames, at);
    assert(item && !strcmp(str(item, "part"), kind));
    return item;
}

static uint32_t request(const char *op, const char *provider, const char *cid, uint32_t before, bool ok)
{
    cJSON_Delete(frames);
    frames = cJSON_CreateArray();
    cJSON *obj = cJSON_CreateObject();
    assert(obj && frames && cJSON_AddStringToObject(obj, "op", op));
    assert(cJSON_AddNumberToObject(obj, "request_id", 123));
    if (provider) assert(cJSON_AddStringToObject(obj, "provider", provider));
    if (cid) assert(cJSON_AddStringToObject(obj, "conversation_id", cid));
    if (before) assert(cJSON_AddNumberToObject(obj, "before", before));
    history_command(7, obj, capture);
    cJSON_Delete(obj);
    count = cJSON_GetArraySize(frames) - 1;
    const cJSON *end = frame(count, "end");
    assert(!!cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(end, "ok")) == ok);
    return num(end, "next_before");
}

static void rooms(void)
{
    reset();
    assert(!request("list", NULL, NULL, 0, true) && !count);
    /* Aa and BB collide under the 31-based ID hash. */
    save("doubao", "Aa", "{\"time\":1}\n第一条问题", "a");
    save("doubao", "BB", "{}\nsecond", "b");
    save("qwen", "Aa", "{}\nthird", "c");
    save("doubao", "Aa", "{}\nlater question", "d");
    for (int i = 0; i < 16; ++i) {
        char cid[16];
        snprintf(cid, sizeof(cid), "room-%d", i);
        save("doubao", cid, "{}\nmore", "x");
    }
    save("doubao", "Aa", "{}\nlatest question", "z");
    uint32_t before = request("list", NULL, NULL, 0, true);
    assert(count == 16 && before == 6);
    assert(!strcmp(str(frame(0, "room"), "title"), "第一条问题"));
    assert(!strcmp(str(frame(0, "room"), "conversation_id"), "Aa"));
    assert(!strcmp(str(frame(15, "room"), "conversation_id"), "room-1"));
    assert(!request("list", NULL, NULL, before, true) && count == 3);
    assert(!strcmp(str(frame(0, "room"), "conversation_id"), "room-0"));
    assert(!strcmp(str(frame(1, "room"), "provider"), "qwen"));
    assert(!strcmp(str(frame(2, "room"), "title"), "second"));
    assert(!request("remove", "doubao", "Aa", 0, true) && !count);
    assert(!request("read", "doubao", "Aa", 0, true) && !count);
    assert(!request("read", "qwen", "Aa", 0, true) && count == 3);
    assert(!*str(frame(0, "turn"), "message_id"));
    assert(!strcmp(str(frame(2, "assistant"), "text"), "c"));
}

static void turns(void)
{
    reset();
    for (unsigned i = 1; i <= 9; ++i)
        save(i == 3 ? "qwen" : "doubao", i == 6 ? "other" : "same", "{}\nhi", "ok");
    uint32_t before = request("read", "doubao", "same", 0, true);
    assert(before == 4 && count == 15);
    const unsigned order[] = {9, 8, 7, 5, 4};
    for (int i = 0; i < 5; ++i) {
        const cJSON *turn = frame(3 * i, "turn");
        assert(num(turn, "seq") == order[i]);
        assert(!strcmp(str(turn, "message_id"), "9007199254740993"));
        assert(!strcmp(str(turn, "question_id"), "456"));
        assert(!strcmp(str(frame(3 * i + 1, "user"), "text"), "{}\nhi"));
        assert(!strcmp(str(frame(3 * i + 2, "assistant"), "text"), "ok"));
    }
    assert(!request("read", "doubao", "same", before, true) && count == 6);
    assert(num(frame(0, "turn"), "seq") == 2 && num(frame(3, "turn"), "seq") == 1);
    fail_frame = 2;
    assert(!request("read", "doubao", "same", 0, false) && count == 2);
    fail_frame = 0;
    assert(!request("remove", "doubao", "bad/cid", 0, false) && !count);
    ready = false;
    assert(!request("list", NULL, NULL, 0, false) && !count);
}

static int check_text(int i, const char *part, const char *expected)
{
    size_t left = strlen(expected);
    while (left) {
        const char *chunk = str(frame(i++, part), "text");
        size_t n = strlen(chunk);
        assert(n && n <= 768 && n <= left && !memcmp(chunk, expected, n));
        assert(((unsigned char)*chunk & 0xc0) != 0x80 && utf8_complete_prefix(chunk, n) == n);
        left -= n;
        expected += n;
    }
    return i;
}

static void page_sizes(void)
{
    reset();
    save("doubao", "size", "{}\na", "short");
    char medium[8192 - 4 + 1];
    memset(medium, 'M', sizeof(medium) - 1);
    medium[sizeof(medium) - 1] = 0;
    save("doubao", "size", "{}\nb", medium);
    save("doubao", "size", "{}\nc", medium);
    char user[800], long_text[20001] = "";
    memset(user, 'u', 767);
    memcpy(user, "{}\n", 3);
    strcpy(user + 767, "🙂？");
    for (unsigned i = 0; i < 2000; ++i) memcpy(long_text + i * 10, "你好🙂", 10);
    save("doubao", "size", user, long_text);
    uint32_t before = request("read", "doubao", "size", 0, true);
    assert(before == 4 && num(frame(0, "turn"), "seq") == 4);
    int i = check_text(1, "user", user);
    assert(check_text(i, "assistant", long_text) == count);
    before = request("read", "doubao", "size", before, true);
    assert(before == 2 && num(frame(0, "turn"), "seq") == 3);
    i = check_text(1, "user", "{}\nc");
    i = check_text(i, "assistant", medium);
    assert(num(frame(i++, "turn"), "seq") == 2);
    i = check_text(i, "user", "{}\nb");
    assert(check_text(i, "assistant", medium) == count);
    assert(!request("read", "doubao", "size", before, true) && count == 3);
    assert(num(frame(0, "turn"), "seq") == 1);
    strcpy(user + 3 + 111, "🙂more");
    save("doubao", "title", user, "short");
    assert(!request("list", NULL, NULL, 0, true) && count == 2);
    assert(strlen(str(frame(0, "room"), "title")) == 111);
}

int main(void)
{
    rooms();
    turns();
    page_sizes();
    reset();
    save("doubao", "broken", "{}\n好\xc0 ok\xe4", "\xed\xa0\x80\xf4\x90\x80\x80🙂");
    assert(!request("list", NULL, NULL, 0, true));
    assert(!strcmp(str(frame(0, "room"), "title"), "好? ok?"));
    assert(!request("read", "doubao", "broken", 0, true));
    assert(!strcmp(str(frame(1, "user"), "text"), "{}\n好? ok?"));
    assert(!strcmp(str(frame(2, "assistant"), "text"), "???????🙂"));
    cJSON_Delete(frames);
    puts("Flash history wire: room and message cursors, Unicode, page limits and deletion passed");
    return 0;
}

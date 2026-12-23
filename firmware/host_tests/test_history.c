#include "history.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

/* NOR rules: erase whole sectors, program only 1 -> 0. Interrupt an
 * operation halfway through it to exercise boot recovery after power loss. */
static uint8_t flash[HISTORY_SIZE], saved[HISTORY_SIZE];
static unsigned reads, writes, erases, fail_at;
static bool fail_read;

static bool read_flash(size_t pos, void *dst, size_t n)
{
    assert(n && pos < sizeof(flash) && n <= sizeof(flash) - pos);
    ++reads;
    if (fail_read) return false;
    memcpy(dst, flash + pos, n);
    return true;
}

static bool write_flash(size_t pos, const void *src, size_t n)
{
    assert(n && pos < sizeof(flash) && n <= sizeof(flash) - pos);
    assert(n <= HISTORY_SECTOR_SIZE - pos % HISTORY_SECTOR_SIZE);
    bool ok = ++writes != fail_at;
    if (!ok) n /= 2;
    const uint8_t *p = src;
    for (size_t i = 0; i < n; ++i) {
        assert((flash[pos + i] & p[i]) == p[i]);
        flash[pos + i] = p[i];
    }
    return ok;
}

static bool erase_flash(size_t pos, size_t n)
{
    assert(n == HISTORY_SECTOR_SIZE && pos % n == 0 && pos < sizeof(flash));
    ++erases;
    bool ok = ++writes != fail_at;
    memset(flash + pos, 0xff, ok ? n : n / 2);
    return ok;
}

static const history_io_t io = {read_flash, write_flash, erase_flash};
static const agent_speech_ref_t ref = {"room1", "9007199254740993", "9999999999999999999", NULL};

static void reboot(void)
{
    fail_at = reads = writes = erases = 0;
    assert(history_init(&io));
}

static void reset(void)
{
    memset(flash, 0xff, sizeof(flash));
    reboot();
}

static bool save_turn(const char *provider, const char *cid, const char *answer)
{
    return history_begin("Q") && history_append(answer) && history_commit(provider, cid, NULL);
}

static void basic(void)
{
    history_record_t first, second;
    assert(!history_init(NULL) && !history_begin("Q"));
    reset();
    assert(!history_get(0, &first) && !history_append("!"));
    assert(!history_begin("") && !history_begin(NULL));
    const char user[] = "{\"time\":123}\n请说你好";
    const char full[] = "{\"time\":123}\n请说你好## 你好！";
    assert(history_begin(user) && !history_begin("busy"));
    assert(history_append("## ") && history_append("你好") && history_append("！"));
    assert(!history_get(0, &first));
    assert(history_commit("doubao", "room1", &ref));
    assert(history_get(0, &first) && first.seq == 1);
    assert(history_begin("Q") && history_append("A"));
    assert(!history_commit("doubao", "wrong-room", &ref));
    assert(history_begin("Q") && !history_commit("doubao", "room2", NULL));
    assert(history_begin("Q") && history_append("abandon"));
    history_abort();
    assert(!history_commit("doubao", "room2", NULL));
    assert(save_turn("qwen", "room2", "hello"));
    reboot();
    assert(history_get(0, &second) && second.seq == 2 && !strcmp(second.provider, "qwen"));
    assert(!second.message_id[0] && !second.question_id[0]);
    assert(history_get(second.seq, &first) && first.seq == 1 && !history_get(first.seq, &second));
    assert(!strcmp(first.conversation_id, ref.conversation_id));
    assert(!strcmp(first.message_id, ref.message_id) && !strcmp(first.question_id, ref.question_id));
    assert(first.user_len == sizeof(user) - 1 && first.answer_len == sizeof(full) - sizeof(user));
    char bytes[sizeof(full)] = {0};
    assert(history_read(&first, 0, bytes, sizeof(bytes) - 1) && !strcmp(bytes, full));
    assert(!history_read(&first, SIZE_MAX, bytes, 1));
    assert(!history_read(&first, 1, bytes, SIZE_MAX));
    assert(!history_read(&first, 0, bytes, sizeof(bytes)));
    assert(!history_read(&first, 0, NULL, 1));
    assert(history_read(&first, sizeof(full) - 1, NULL, 0));
    assert(history_read(&second, 1, bytes, 5) && !memcmp(bytes, "hello", 5));
    fail_read = true;
    assert(!history_init(&io) && !history_get(0, &second));
    fail_read = false;
}

static char text[HISTORY_TEXT_MAX + 1], result[HISTORY_TEXT_MAX];
static void wrap(void)
{
    reset();
    const unsigned capacity = HISTORY_SIZE / HISTORY_SECTOR_SIZE;
    for (unsigned i = 0; i < capacity + 255; ++i) assert(save_turn("doubao", "room1", "A"));
    reboot();
    history_record_t r, oldest;
    reads = 0;
    uint32_t before = 0;
    for (unsigned i = 0; i < capacity; ++i) {
        assert(history_get(before, &r) && r.seq == capacity + 255 - i);
        before = r.seq;
    }
    assert(!history_get(before, &oldest) && reads == capacity);
    oldest = r;

    /* Next head is the last sector. A single turn spans the ring end. */
    assert(history_begin("Q"));
    for (size_t i = 0; i < HISTORY_TEXT_MAX; ++i) text[i] = (char)('a' + i % 26);
    assert(!history_append(text)); /* combined text exceeds the cap by one */
    assert(!history_commit("qwen", "long", NULL));
    assert(history_begin("Q"));
    size_t offset = 1;
    while (offset < HISTORY_TEXT_MAX) {
        size_t n = offset % 1009 + 1;
        if (n > HISTORY_TEXT_MAX - offset) n = HISTORY_TEXT_MAX - offset;
        char next = text[offset + n];
        text[offset + n] = 0;
        assert(history_append(text + offset));
        text[offset + n] = next;
        offset += n;
    }
    assert(history_commit("qwen", "long", NULL));
    assert(erases == 33 && !history_read(&oldest, 0, result, 1));
    for (int pass = 0; pass < 2; ++pass) {
        if (pass) reboot();
        assert(history_get(0, &r) && r.seq == capacity + 256 && r.user_len == 1);
        assert(r.answer_len == HISTORY_TEXT_MAX - 1 && !history_read(&oldest, 0, result, 1));
        reads = 0;
        assert(history_read(&r, 0, result, sizeof(result)) && reads == 2);
        assert(result[0] == 'Q' && !memcmp(result + 1, text + 1, sizeof(result) - 1));
        assert(history_read(&r, 3800, result, 500) && !memcmp(result, text + 3800, 500));
        unsigned count = 1;
        while (history_get(r.seq, &r)) ++count;
        assert(count == capacity - 33 + 1);
    }
    /* Fill all remaining sectors, then overwrite the head of the long turn.
     * Its continuation sectors must not become independent records. */
    assert(history_get(0, &r));
    for (unsigned i = 0; i < capacity - 33 + 1; ++i) assert(save_turn("qwen", "small", "B"));
    reboot();
    assert(!history_read(&r, 0, result, 1));
    assert(history_get(0, &r) && r.seq == capacity + 256 + capacity - 33 + 1);
}

static void torn_turn(void)
{
    reset();
    assert(save_turn("doubao", "first", "retained"));
    memcpy(saved, flash, sizeof(flash));
    text[8300] = 0;
    writes = 0;
    assert(save_turn("doubao", "second", text));
    unsigned total = writes;
    history_record_t r;
    for (unsigned cut = 1; cut <= total; ++cut) {
        memcpy(flash, saved, sizeof(flash));
        reboot();
        fail_at = cut;
        assert(!save_turn("doubao", "second", text));
        reboot();
        assert(history_get(0, &r) && r.seq == 1 && !history_get(1, &r));
        assert(save_turn("doubao", "third", "retry"));
        assert(history_get(0, &r) && !strcmp(r.conversation_id, "third"));
    }
    /* Corrupting either metadata or a byte in a continuation sector is
     * detected during scanning, without losing an adjacent good record. */
    for (unsigned i = 0; i < 2; ++i) {
        memcpy(flash, saved, sizeof(flash));
        reboot();
        assert(save_turn("doubao", "second", text));
        flash[(i + 1) * HISTORY_SECTOR_SIZE + 100] ^= 0x04;
        reboot();
        assert(history_get(0, &r) && r.seq == 1);
    }
}

static void remove_room(void)
{
    reset();
    assert(save_turn("doubao", "same", "old"));
    assert(save_turn("qwen", "same", "different provider"));
    assert(save_turn("doubao", "other", "different room"));
    assert(save_turn("doubao", "same", "new"));
    history_record_t removed, r;
    assert(history_get(0, &removed));
    memcpy(saved, flash, sizeof(flash));
    /* A single marker bit error must not look like a pending room deletion. */
    flash[3 * HISTORY_SECTOR_SIZE] ^= 1;
    reboot();
    assert(history_get(2, &r) && r.seq == 1);
    for (unsigned cut = 0; cut <= 3; ++cut) {
        memcpy(flash, saved, sizeof(flash));
        reboot();
        fail_at = cut;
        assert(history_remove("doubao", "same") == !cut && !erases);
        reboot();
        assert(!history_read(&removed, 0, result, 1));
        assert(history_get(0, &r) && r.seq == 3);
        assert(history_get(3, &r) && r.seq == 2 && !history_get(2, &r));
        assert(history_remove("doubao", "same")); /* idempotent */
        assert(history_remove("qwen", "same") && history_remove("doubao", "other"));
        reboot();
        assert(!history_get(0, &r) && save_turn("doubao", "same", "fresh"));
        assert(history_get(0, &r) && r.seq == 5);
    }
}

static void remove_during_turn(void)
{
    for (unsigned cut = 0; cut <= 4; ++cut) {
        reset();
        assert(save_turn("doubao", "other", "old"));
        assert(save_turn("doubao", "active", "previous"));
        assert(save_turn("doubao", "other", "latest"));
        /* Keep both programmed sectors and an unflushed tail at deletion. */
        memset(text, 'x', 4567);
        text[4567] = 0;
        assert(history_begin("Question") && history_append(text));
        unsigned erased = erases;
        fail_read = cut == 4;
        fail_at = cut ? writes + cut : 0;
        assert(history_remove("doubao", "other") == !cut);
        assert(erases == erased);
        fail_read = false;
        fail_at = 0;
        if (cut == 4) assert(history_remove("doubao", "other"));
        assert(history_append("尾") && history_commit("doubao", "active", NULL));
        for (unsigned pass = 0; pass < 2; ++pass) {
            if (pass) reboot();
            history_record_t r;
            assert(history_get(0, &r) && r.seq == 4 && r.user_len == 8 && r.answer_len == 4570);
            assert(history_read(&r, 0, result, 4578));
            assert(!memcmp(result, "Question", 8) && !memcmp(result + 8, text, 4567));
            assert(!memcmp(result + 4575, "尾", 3));
            assert(history_get(4, &r) && r.seq == 2 && !history_get(2, &r));
        }
    }
}

int main(void)
{
    basic();
    wrap();
    torn_turn();
    remove_room();
    remove_during_turn();
    puts("Flash history: persistence, bounds, wrap, eviction, CRC, torn writes and deletion passed");
    return 0;
}

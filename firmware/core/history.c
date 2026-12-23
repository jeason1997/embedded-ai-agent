#include "history.h"

#include <string.h>

/* One turn starts at a sector boundary. Its text follows the reserved
 * header, wrapping at the partition end if necessary. A power cut before
 * the last four-byte write leaves no committed header. */
enum { SECTORS = HISTORY_SIZE / HISTORY_SECTOR_SIZE };
#define COMMITTED 0x31545349u /* IST1 */
#define REMOVING (COMMITTED & ~0xffu)

typedef struct {
    uint32_t marker;
    uint32_t header_crc;
    uint32_t text_crc;
    history_record_t record;
} header_t;

_Static_assert(sizeof(header_t) == 248, "change history format version when changing layout");
_Static_assert(HISTORY_TEXT_MAX + sizeof(header_t) < HISTORY_SIZE, "turn must fit in ring");

static struct {
    history_io_t io;
    uint32_t seq[SECTORS]; /* zero for invalid, deleted, or continuation sectors */
    uint32_t latest;
    unsigned head;
    unsigned removing; /* deletion intent sector + 1, zero when idle */
    bool ready;
    struct {
        unsigned sector;
        uint32_t seq, length;
    } cursor;
    struct {
        uint32_t user, total, crc;
        size_t pending;
        uint8_t buf[512];
    } turn;
} logbook;

static uint32_t crc32(uint32_t crc, const void *data, size_t size)
{
    const uint8_t *p = data;
    while (size--) {
        crc ^= *p++;
        for (unsigned i = 0; i < 8; ++i)
            crc = (crc >> 1) ^ (crc & 1 ? 0xedb88320u : 0);
    }
    return crc;
}

static uint32_t header_crc(const header_t *h)
{
    return ~crc32(crc32(UINT32_MAX, &h->text_crc, sizeof(h->text_crc)),
                  &h->record, sizeof(h->record));
}

static bool valid_header(const header_t *h)
{
    const history_record_t *r = &h->record;
    return h->header_crc == header_crc(h) && r->seq && r->user_len && r->answer_len &&
           r->user_len < HISTORY_TEXT_MAX && r->answer_len <= HISTORY_TEXT_MAX - r->user_len &&
           r->provider[0] && !r->provider[sizeof(r->provider) - 1] &&
           r->conversation_id[0] && agent_valid_id(r->conversation_id) &&
           agent_valid_id(r->message_id) && agent_valid_id(r->question_id);
}

static size_t base(unsigned sector)
{
    return sector * HISTORY_SECTOR_SIZE;
}

static unsigned next_sector(unsigned sector, uint32_t length)
{
    return (sector + (sizeof(header_t) + length + HISTORY_SECTOR_SIZE - 1) /
                     HISTORY_SECTOR_SIZE) % SECTORS;
}

static bool read_text(unsigned sector, size_t offset, uint8_t *dst, size_t len)
{
    size_t pos = (base(sector) + sizeof(header_t) + offset) % HISTORY_SIZE;
    size_t first = HISTORY_SIZE - pos;
    if (first > len) first = len;
    return logbook.io.read(pos, dst, first) &&
           (first == len || logbook.io.read(0, dst + first, len - first));
}

/* A delete first clears a byte of the newest matching header. Invalidate the
 * remaining markers before clearing that intent, so boot can finish a room
 * deletion interrupted by power loss without touching other providers. */
static bool finish_remove(unsigned sector, const history_record_t *room)
{
    uint32_t zero = 0;
    for (unsigned i = 0; i < SECTORS; ++i) {
        if (!logbook.seq[i] || logbook.seq[i] >= room->seq) continue;
        header_t h;
        if (!logbook.io.read(base(i), &h, sizeof(h))) return false;
        if (!valid_header(&h) || h.record.seq != logbook.seq[i]) return false;
        if (strcmp(room->provider, h.record.provider) ||
            strcmp(room->conversation_id, h.record.conversation_id)) continue;
        if (!logbook.io.write(base(i), &zero, sizeof(zero))) return false;
        logbook.seq[i] = 0;
    }
    return logbook.io.write(base(sector), &zero, sizeof(zero));
}

/* Deleting an unrelated room must never reuse a live writer's staging
 * buffer. On a failed write, inspect the actual marker on the next access
 * instead of rescanning the whole partition or abandoning that writer. */
static bool resume_remove(void)
{
    if (!logbook.removing) return true;
    unsigned sector = logbook.removing - 1;
    header_t h;
    if (!logbook.io.read(base(sector), &h, sizeof(h)) || !valid_header(&h)) return false;
    if (h.marker != COMMITTED) logbook.seq[sector] = 0;
    if (h.marker == REMOVING && !finish_remove(sector, &h.record)) return false;
    logbook.removing = 0;
    return true;
}

bool history_init(const history_io_t *io)
{
    memset(&logbook, 0, sizeof(logbook));
    if (!io || !io->read || !io->write || !io->erase) return false;
    logbook.io = *io;
    header_t h;
    for (unsigned i = 0; i < SECTORS; ++i) {
        if (!io->read(base(i), &h, sizeof(h))) return false;
        if (h.marker == UINT32_MAX || !valid_header(&h)) continue;
        uint32_t length = h.record.user_len + h.record.answer_len;
        /* Deleted headers still preserve sequence numbers and the wear
         * position. Do not recycle a stale cursor when deleting the last room. */
        if (h.record.seq > logbook.latest) {
            logbook.latest = h.record.seq;
            logbook.head = next_sector(i, length);
        }
        if (h.marker == REMOVING) logbook.removing = i + 1;
        if (h.marker != COMMITTED) continue;
        uint32_t crc = UINT32_MAX;
        for (size_t offset = 0; offset < length;) {
            size_t n = length - offset;
            if (n > sizeof(logbook.turn.buf)) n = sizeof(logbook.turn.buf);
            if (!read_text(i, offset, logbook.turn.buf, n)) return false;
            crc = crc32(crc, logbook.turn.buf, n);
            offset += n;
        }
        if (~crc == h.text_crc) logbook.seq[i] = h.record.seq;
    }
    if (!resume_remove()) return false;
    logbook.ready = true;
    return true;
}

void history_abort(void)
{
    logbook.turn.user = 0;
    logbook.turn.total = 0;
    logbook.turn.pending = 0;
}

static bool fail_turn(void)
{
    history_abort();
    return false;
}

/* Never erase the next sector until there is actual text to put in it.
 * Evict a previous header before its first sector is erased. */
static bool flush(void)
{
    size_t n = logbook.turn.pending;
    if (!n) return true;
    size_t offset = logbook.turn.total - n;
    size_t pos = (base(logbook.head) + sizeof(header_t) + offset) % HISTORY_SIZE;
    if (!offset || pos % HISTORY_SECTOR_SIZE == 0) {
        unsigned sector = pos / HISTORY_SECTOR_SIZE;
        if (logbook.removing == sector + 1 && !resume_remove()) return false;
        logbook.seq[sector] = 0;
        if (!logbook.io.erase(base(sector), HISTORY_SECTOR_SIZE)) return false;
    }
    if (!logbook.io.write(pos, logbook.turn.buf, n)) return false;
    logbook.turn.pending = 0;
    return true;
}

static bool append(const char *text, size_t len)
{
    if (len > HISTORY_TEXT_MAX - logbook.turn.total) return fail_turn();
    logbook.turn.crc = crc32(logbook.turn.crc, text, len);
    while (len) {
        size_t free = sizeof(logbook.turn.buf) - logbook.turn.pending;
        size_t left = HISTORY_SECTOR_SIZE - (sizeof(header_t) + logbook.turn.total) % HISTORY_SECTOR_SIZE;
        size_t n = free < left ? free : left;
        if (n > len) n = len;
        memcpy(logbook.turn.buf + logbook.turn.pending, text, n);
        logbook.turn.total += n;
        logbook.turn.pending += n;
        len -= n;
        text += n;
        if ((n == left || n == free) && !flush()) return fail_turn();
    }
    return true;
}

bool history_begin(const char *user)
{
    if (!logbook.ready || logbook.turn.user || !user || !*user || logbook.latest == UINT32_MAX)
        return false;
    logbook.turn.crc = UINT32_MAX;
    if (!append(user, strlen(user))) return false;
    logbook.turn.user = logbook.turn.total;
    return true;
}

bool history_append(const char *delta)
{
    if (!logbook.turn.user || !delta) return fail_turn();
    return append(delta, strlen(delta));
}

bool history_commit(const char *provider, const char *cid, const agent_speech_ref_t *ref)
{
    header_t h = {0};
    history_record_t *r = &h.record;
    if (!logbook.turn.user || logbook.turn.total == logbook.turn.user || !provider || !*provider ||
        strlen(provider) >= sizeof(r->provider) || !agent_valid_id(cid) || !*cid) return fail_turn();
    if (ref) {
        if (!agent_valid_id(ref->conversation_id) || strcmp(ref->conversation_id, cid) ||
            !ref->message_id[0] || !agent_valid_id(ref->message_id) ||
            !agent_valid_id(ref->question_id)) return fail_turn();
        strcpy(r->message_id, ref->message_id);
        strcpy(r->question_id, ref->question_id);
    }
    r->seq = logbook.latest + 1;
    strcpy(r->provider, provider);
    strcpy(r->conversation_id, cid);
    r->user_len = logbook.turn.user;
    r->answer_len = logbook.turn.total - r->user_len;
    h.text_crc = ~logbook.turn.crc;
    h.header_crc = header_crc(&h);
    h.marker = COMMITTED;
    size_t pos = base(logbook.head);
    const size_t skip = sizeof(h.marker);
    if (!flush() || !logbook.io.write(pos + skip, (const uint8_t *)&h + skip, sizeof(h) - skip) ||
        !logbook.io.write(pos, &h.marker, sizeof(h.marker))) return fail_turn();
    logbook.seq[logbook.head] = logbook.latest = r->seq;
    logbook.head = next_sector(logbook.head, logbook.turn.total);
    history_abort();
    return true;
}

bool history_get(uint32_t before, history_record_t *out)
{
    if (!logbook.ready || !out || !resume_remove()) return false;
    unsigned best = SECTORS;
    for (unsigned i = 0; i < SECTORS; ++i) {
        uint32_t seq = logbook.seq[i];
        if (seq && (!before || seq < before) && (best == SECTORS || seq > logbook.seq[best]))
            best = i;
    }
    if (best == SECTORS) return false;
    header_t h;
    if (!logbook.io.read(base(best), &h, sizeof(h)) || h.marker != COMMITTED ||
        !valid_header(&h) || h.record.seq != logbook.seq[best]) return false;
    *out = h.record;
    logbook.cursor.sector = best;
    logbook.cursor.seq = out->seq;
    logbook.cursor.length = out->user_len + out->answer_len;
    return true;
}

bool history_read(const history_record_t *record, size_t offset, void *dst, size_t len)
{
    if (!logbook.ready || !record || !record->seq || (!dst && len) || !resume_remove()) return false;
    if (logbook.cursor.seq != record->seq) {
        history_record_t found;
        if (!history_get(record->seq + 1, &found) || found.seq != record->seq) return false;
    }
    unsigned i = logbook.cursor.sector;
    if (logbook.seq[i] != record->seq || offset > logbook.cursor.length ||
        len > logbook.cursor.length - offset) return false;
    return !len || read_text(i, offset, dst, len);
}

bool history_remove(const char *provider, const char *cid)
{
    if (!logbook.ready || !provider || !*provider || !agent_valid_id(cid) || !*cid ||
        !resume_remove()) return false;
    history_record_t room = {0};
    unsigned sector = SECTORS;
    for (unsigned i = 0; i < SECTORS; ++i) {
        if (logbook.seq[i] <= room.seq) continue;
        header_t h;
        if (!logbook.io.read(base(i), &h, sizeof(h)) || !valid_header(&h) ||
            h.record.seq != logbook.seq[i]) return false;
        if (!strcmp(provider, h.record.provider) && !strcmp(cid, h.record.conversation_id)) {
            room = h.record;
            sector = i;
        }
    }
    if (sector == SECTORS) return true;
    uint32_t pending = REMOVING;
    logbook.removing = sector + 1;
    return logbook.io.write(base(sector), &pending, sizeof(pending)) && resume_remove();
}

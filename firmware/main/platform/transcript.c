#include "transcript.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "esp_partition.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const esp_partition_t *partition;
static SemaphoreHandle_t lock;
static bool ready, writing;
static uint32_t committed;
static char active_id[AGENT_ID_SIZE];
static const char *active_provider;

static bool load(size_t offset, void *dst, size_t len)
{
    return esp_partition_read(partition, offset, dst, len) == ESP_OK;
}

static bool store(size_t offset, const void *src, size_t len)
{
    return esp_partition_write(partition, offset, src, len) == ESP_OK;
}

static bool erase(size_t offset, size_t len)
{
    return esp_partition_erase_range(partition, offset, len) == ESP_OK;
}

void transcript_start(void)
{
    partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x41, "chat_history");
    lock = xSemaphoreCreateMutex();
    const history_io_t io = { .read = load, .write = store, .erase = erase };
    ready = lock && partition && partition->size == HISTORY_SIZE && !partition->encrypted &&
            history_init(&io);
    puts(ready ? "[history] ready" : "[history] unavailable, check partition table");
}

bool transcript_ready(void) { return ready; }
uint32_t transcript_seq(void) { return committed; }

/* The user field begins with one JSON metadata line, followed by unescaped
 * UTF-8. An imported record can keep both messages' original metadata.
 * Never store the ASR instruction prefix, embedded image URL or audio. */
static bool begin_record(const char *text, bool image)
{
    const char *suffix = image ? "\n[附图片链接]" : "";
    size_t cap = strlen(text) + strlen(suffix) + 80;
    char *user = malloc(cap);
    if (!user) return false;
    unsigned long now = (unsigned long)time(NULL);
    int n = snprintf(user, cap, "{\"user\":{\"time\":%lu},\"assistant\":{\"time\":%lu}}\n%s%s",
                     now, now, text, suffix);
    bool ok = n > 0 && (size_t)n < cap && history_begin(user);
    free(user);
    return ok;
}

void transcript_event(const agent_t *agent, const agent_request_t *r,
                      agent_event_t kind, const char *value)
{
    if (!ready || r->action == AGENT_SPEAK) return;
    bool start = (kind == AGENT_THINKING && r->action == AGENT_TEXT) || kind == AGENT_TRANSCRIPT;
    if (!start && kind != AGENT_DELTA && kind != AGENT_ASSISTANT) return;
    xSemaphoreTake(lock, portMAX_DELAY);
    if (start) {
        committed = 0;
        active_provider = agent->chat->name;
        strcpy(active_id, r->prompt.conversation_id);
        writing = begin_record(kind == AGENT_TRANSCRIPT ? value : r->prompt.text, r->prompt.image_url != NULL);
    } else if (writing && kind == AGENT_DELTA) {
        writing = history_append(value);
    } else if (writing && kind == AGENT_ASSISTANT) {
        const agent_speech_ref_t *ref = agent_current_reply(agent);
        if (ref && strcmp(ref->conversation_id, value)) ref = NULL;
        history_record_t newest;
        if (history_commit(active_provider, value, ref) && history_get(0, &newest))
            committed = newest.seq;
        writing = false;
    }
    xSemaphoreGive(lock);
}

void transcript_end(void)
{
    if (!ready) return;
    xSemaphoreTake(lock, portMAX_DELAY);
    if (writing) history_abort();
    writing = false;
    xSemaphoreGive(lock);
}

/* Never hold the storage lock during socket writes. */
bool transcript_get(uint32_t before, history_record_t *record)
{
    if (!ready) return false;
    xSemaphoreTake(lock, portMAX_DELAY);
    bool ok = history_get(before, record);
    xSemaphoreGive(lock);
    return ok;
}

bool transcript_read(const history_record_t *record, size_t offset, void *dst, size_t len)
{
    if (!ready) return false;
    xSemaphoreTake(lock, portMAX_DELAY);
    bool ok = history_read(record, offset, dst, len);
    xSemaphoreGive(lock);
    return ok;
}

bool transcript_remove(const char *provider, const char *cid)
{
    if (!ready) return false;
    xSemaphoreTake(lock, portMAX_DELAY);
    if (writing && !strcmp(active_provider, provider) && !strcmp(active_id, cid)) {
        history_abort();
        writing = false;
    }
    bool ok = history_remove(provider, cid);
    xSemaphoreGive(lock);
    return ok;
}

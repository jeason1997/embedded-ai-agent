#include "runtime.h"
#include "device.h"
#include "transcript.h"
#include <string.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"

/* One worker owns each conversation turn, including its optional audio task. */
static struct {
    const agent_t *agent;
    SemaphoreHandle_t lock;
    SemaphoreHandle_t wake;
    bool busy;
    char current[AGENT_ID_SIZE];
    agent_frontend_t frontend;
    agent_request_t request;
    char id[AGENT_ID_SIZE];
    char text[AGENT_TEXT_MAX + 1];
    char image[AGENT_IMAGE_MAX + 1];
} s;

/* Only the turn owner starts and joins this task. On a constrained heap
 * the core consumes the same spool once the chat connection is closed. */
static struct {
    void (*run)(void *);
    void *ctx;
    SemaphoreHandle_t done;
} speech_job;

static void speech_worker(void *arg)
{
    speech_job.run(speech_job.ctx);
    xSemaphoreGive(speech_job.done);
    vTaskDelete(NULL);
}

static bool start_speech(void (*run)(void *), void *ctx)
{
    size_t available = heap_caps_get_free_size(MALLOC_CAP_8BIT);
#ifdef AGENT_LUA
    printf("[tts] parallel candidate free=%u\n",(unsigned)available);
#endif
    if (available < 86016) return false;
    if (!speech_job.done) speech_job.done = xSemaphoreCreateBinary();
    if (!speech_job.done) return false;
    speech_job.run = run;
    speech_job.ctx = ctx;
    return xTaskCreate(speech_worker, "agent_tts", 12288, NULL, 5, NULL) == pdPASS;
}

static void join_speech(void)
{
    xSemaphoreTake(speech_job.done, portMAX_DELAY);
}

const agent_executor_t runtime_speech = { .start = start_speech, .join = join_speech };

static void set_id(const char *id)
{
    if (strcmp(s.current, id) == 0) return;
    strcpy(s.current, id);
    if (s.agent->chat->persistent) device_save_id(id);
}

/* The runtime already serializes all frontends. Record one confirmed turn
 * regardless of the display, including if playback later fails. */
static bool recorded_event(agent_event_t kind, const char *value, void *ctx)
{
    transcript_event(s.agent, &s.request, kind, value);
    return s.frontend.event(kind, value, ctx);
}

static void worker(void *arg)
{
    for (;;) {
        xSemaphoreTake(s.wake, portMAX_DELAY);
        agent_frontend_t frontend = s.frontend;
        agent_frontend_t recording = frontend;
        recording.event = recorded_event;
        char id[AGENT_ID_SIZE] = "";
        agent_run(s.agent, &s.request, &recording, id);
        transcript_end();

        xSemaphoreTake(s.lock, portMAX_DELAY);
        if (id[0] && agent_valid_id(id)) set_id(id);
        s.busy = false;
        xSemaphoreGive(s.lock);
        /* Never invoke an adapter with the scheduler lock held. */
        frontend.event(AGENT_IDLE, NULL, frontend.ctx);
    }
}

esp_err_t runtime_start(const agent_t *agent, const char *id)
{
    transcript_start();
    s.agent = agent;
    if (agent_valid_id(id)) strcpy(s.current, id);
    s.lock = xSemaphoreCreateMutex();
    s.wake = xSemaphoreCreateBinary();
    if (!s.lock || !s.wake) return ESP_ERR_NO_MEM;
    return xTaskCreate(worker, "agent", 12288, NULL, 5, NULL) == pdPASS
        ? ESP_OK : ESP_ERR_NO_MEM;
}

const agent_t *runtime_agent(void)
{
    return s.agent;
}

void runtime_id(char out[AGENT_ID_SIZE])
{
    xSemaphoreTake(s.lock, portMAX_DELAY);
    strcpy(out, s.current);
    xSemaphoreGive(s.lock);
}

bool runtime_reset(void)
{
    xSemaphoreTake(s.lock, portMAX_DELAY);
    bool idle = !s.busy;
    if (idle) set_id("");
    xSemaphoreGive(s.lock);
    return idle;
}

const char *runtime_submit(const agent_request_t *request, const agent_frontend_t *frontend)
{
    const char *error = agent_validate(s.agent, request, frontend);
    if (error) return error;
    xSemaphoreTake(s.lock, portMAX_DELAY);
    if (s.busy) {
        xSemaphoreGive(s.lock);
        return "设备正在处理上一轮请求";
    }
    s.busy = true;
    s.frontend = *frontend;
    s.request = *request;
    const agent_prompt_t *p = &request->prompt;
    strcpy(s.id, p->conversation_id ? p->conversation_id : s.current);
    strcpy(s.text, p->text ? p->text : "");
    strcpy(s.image, p->image_url ? p->image_url : "");
    s.request.prompt = (agent_prompt_t){
        .conversation_id = s.id, .text = s.text,
        .image_url = s.image[0] ? s.image : NULL,
    };
    xSemaphoreGive(s.lock);
    xSemaphoreGive(s.wake);
    return NULL;
}

#include "runtime.h"
#include "device.h"
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

/* A single worker serializes all TLS sessions and conversation updates. */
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

static void set_id(const char *id)
{
    if (strcmp(s.current, id) == 0) return;
    strcpy(s.current, id);
    if (s.agent->chat->persistent) device_save_id(id);
}

static void worker(void *arg)
{
    for (;;) {
        xSemaphoreTake(s.wake, portMAX_DELAY);
        agent_frontend_t frontend = s.frontend;
        char id[AGENT_ID_SIZE] = "";
        agent_run(s.agent, &s.request, &frontend, id);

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

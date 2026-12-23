#pragma once

#include "agent.h"
#include "esp_err.h"

esp_err_t runtime_start(const agent_t *agent, const char *id);
extern const agent_executor_t runtime_speech;
const agent_t *runtime_agent(void);
void runtime_id(char out[AGENT_ID_SIZE]);
bool runtime_reset(void);

/* Copies input synchronously. A missing ID uses the current device session.
 * Frontend ctx must remain valid until its AGENT_IDLE notification. */
const char *runtime_submit(const agent_request_t *request, const agent_frontend_t *frontend);

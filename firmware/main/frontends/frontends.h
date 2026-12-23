#pragma once
#include "agent.h"
#include "esp_err.h"

esp_err_t web_start(void);
void console_run(void);
bool console_event(agent_event_t kind, const char *value, void *ctx);
bool i2s_available(void);
const char *i2s_start(void);
void i2s_stop(void);
void i2s_autostart(void);

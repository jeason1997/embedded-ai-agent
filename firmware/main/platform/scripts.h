#pragma once

#include "agent.h"
void scripts_start(void);
const char *script_identity(void);
void script_command(const char *line, char *reply, size_t size);
bool script_exchange(const agent_chat_t *, const agent_prompt_t *, char *,
                     agent_delta_fn, bool (*)(void *), void *);
#define SOURCE_MAX 1200

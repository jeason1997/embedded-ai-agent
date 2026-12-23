#pragma once
#include "agent.h"

void device_start(const agent_chat_t *chat, char id[AGENT_ID_SIZE]);
void device_save_id(const char *id);
extern const agent_spool_t device_spool;

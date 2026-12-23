#pragma once
#include "history.h"

void transcript_start(void);
void transcript_event(const agent_t *agent, const agent_request_t *request,
                      agent_event_t kind, const char *value);
void transcript_end(void);
bool transcript_ready(void);
uint32_t transcript_seq(void);
bool transcript_get(uint32_t before, history_record_t *record);
bool transcript_read(const history_record_t *record, size_t offset, void *dst, size_t len);
bool transcript_remove(const char *provider, const char *cid);

#pragma once
#include "agent.h"

#define SENTENCE_MAX 180
typedef struct {
    char text[SENTENCE_MAX + 1];
    size_t len;
    agent_delta_fn speak;
    void *ctx;
} sentences_t;

/* Input chunks must start and end on UTF-8 boundaries. */
size_t utf8_complete_prefix(const char *data, size_t len);
bool sentences_append(sentences_t *st, const char *text);
bool sentences_finish(sentences_t *st);

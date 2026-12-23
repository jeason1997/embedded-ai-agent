#pragma once
#include "agent.h"

#define SENTENCE_MAX 180

/* Only the current sentence and unfinished Markdown delimiters are held.
 * A fenced block or a link destination may be arbitrarily long. */
typedef struct sentences {
    char text[SENTENCE_MAX + 1];
    size_t len;
    agent_delta_fn speak;
    void *ctx;
    bool content;
    bool line_started;
    bool bang;
    bool after_label;
    bool in_url;
    unsigned image_depth;
    unsigned destination_depth;
    unsigned inline_ticks;
    unsigned fence_width;
    char fence;
    char run;
    unsigned width;
    char prefix[12]; /* "https://" or up to nine digits and a list marker */
    unsigned used;
} sentences_t;

/* Input chunks must start and end on UTF-8 boundaries. */
size_t utf8_complete_prefix(const char *data, size_t len);
bool sentences_append(sentences_t *st, const char *text);
bool sentences_finish(sentences_t *st);

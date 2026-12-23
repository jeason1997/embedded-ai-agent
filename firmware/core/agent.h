#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define AGENT_ID_SIZE 64
#define AGENT_TEXT_MAX 1800
#define AGENT_IMAGE_MAX 768
#define AGENT_INPUT_HZ 16000
#ifndef AGENT_OUTPUT_HZ
#define AGENT_OUTPUT_HZ 12000
#endif
#define AGENT_CAPTURE_MS 25000

/* All callbacks are synchronous. Strings and samples are borrowed during the
 * call. Return false to stop delivery. PCM is mono signed 16-bit, native order. */
typedef bool (*agent_delta_fn)(const char *delta, void *ctx);
typedef bool (*agent_pcm_fn)(const int16_t *pcm, size_t samples, void *ctx);
/* Contiguous slices of an Ogg Opus stream, independent of page boundaries. */
typedef bool (*agent_ogg_opus_fn)(const uint8_t *data, size_t bytes, void *ctx);
typedef bool (*agent_capture_fn)(agent_pcm_fn sink, void *sink_ctx, void *ctx);

typedef struct {
    const char *text;
    const char *image_url;
    const char *conversation_id;  /* "" starts a new conversation */
} agent_prompt_t;

/* Numeric provider IDs are opaque strings. No numeric conversions. */
typedef struct {
    char conversation_id[AGENT_ID_SIZE];
    char message_id[AGENT_ID_SIZE];
    char question_id[AGENT_ID_SIZE]; /* optional */
    /* Optional provider-private routing IDs for a live answer only. Immutable
     * through the end of this turn, never supplied by a playback client. */
    const void *live_context;
} agent_speech_ref_t;

/* A background reader polls for the immutable answer reference while it
 * establishes a connection. False means pending, true + NULL means done. */
typedef bool (*agent_reply_poll_fn)(void *ctx, const agent_speech_ref_t **out);

typedef struct {
    const char *name;
    bool image;
    bool persistent;
    const char *default_id;
    bool (*configured)(void);  /* optional local check, never a network probe */
    /* Optionally call emit(NULL, ctx) on connection to prewarm speech.
     * Nonempty UTF-8 deltas are the only user-visible content. */
    bool (*chat)(const agent_prompt_t *prompt, char out_id[AGENT_ID_SIZE],
                 agent_delta_fn emit, void *ctx);
    /* Optional. Borrowed until the next chat callback or turn. */
    const agent_speech_ref_t *(*current_reply)(void);
} agent_chat_t;

/* A synthesizer pulls the entire utterance through produce(). Its writer
 * accepts normalized text, or NULL to service incoming audio while the next
 * text chunk is pending. A single utterance can span many network packets. */
typedef struct {
    bool streaming;  /* prewarm while waiting for the model */
    bool (*produce)(agent_delta_fn write, void *writer, void *ctx);
    bool (*interrupted)(void *ctx);
    agent_pcm_fn play;
    void *ctx;
    agent_ogg_opus_fn play_ogg_opus; /* mutually exclusive with play */
    bool (*answer_finished)(void *ctx);
} agent_synthesis_t;

/* The recognizer calls capture only after it is ready to receive samples.
 * Speech operations return NULL on success or a static error message. */
typedef struct {
    const char *name;
    bool (*configured)(void);
    const char *(*recognize)(agent_capture_fn capture, agent_delta_fn partial,
                             void *ctx, char *text, size_t capacity);
    const char *(*synthesize)(const agent_synthesis_t *stream);
    /* Optional provider-native speech. No text source is supplied. */
    bool (*accepts_reply)(const char *chat_provider);
    const char *(*read_reply)(const agent_speech_ref_t *ref, const agent_synthesis_t *stream);
    unsigned ogg_opus_hz; /* source rate, zero when passthrough is unavailable */
    /* Optional native reader that can connect before the first answer delta. */
    const char *(*stream_reply)(const agent_synthesis_t *stream, agent_reply_poll_fn poll);
} agent_speech_t;

/* One writer appends text. One reader can consume committed byte ranges. */
typedef struct {
    bool (*begin)(void);
    bool (*append)(const char *data, size_t len);
    bool (*read)(size_t offset, char *data, size_t len);
} agent_spool_t;

/* Optional concurrent speech consumer. A successful start requires a join. */
typedef struct {
    bool (*start)(void (*run)(void *), void *ctx);
    void (*join)(void);
} agent_executor_t;

typedef struct {
    const agent_chat_t *chat;
    const agent_speech_t *speech; /* optional */
    const agent_spool_t *spool;
    /* Optional multi-step exchange. Only final answer deltas reach emit. */
    bool (*exchange)(const agent_chat_t *, const agent_prompt_t *, char *,
                     agent_delta_fn emit, bool (*cancelled)(void *), void *);
    const agent_executor_t *executor;
} agent_t;

typedef enum {
    AGENT_LISTENING, AGENT_PARTIAL, AGENT_TRANSCRIPT, AGENT_THINKING,
    AGENT_DELTA, AGENT_ASSISTANT, AGENT_SPEAKING, AGENT_ERROR, AGENT_IDLE
} agent_event_t;

typedef struct {
    /* value is text, error detail or the conversation ID for AGENT_ASSISTANT. */
    bool (*event)(agent_event_t kind, const char *value, void *ctx);
    agent_capture_fn capture;
    agent_pcm_fn play;
    bool (*interrupted)(void *ctx);
    void *ctx;
    agent_ogg_opus_fn play_ogg_opus; /* optional, preferred over PCM when supported */
} agent_frontend_t;

typedef enum { AGENT_TEXT, AGENT_VOICE, AGENT_SPEAK } agent_action_t;
typedef struct {
    agent_action_t action;
    agent_prompt_t prompt;
    bool tts;
    agent_speech_ref_t speech_ref; /* manual replay by ID */
    /* Optional caller-owned state for a manual read spanning multiple
     * requests. The owner keeps it alive through the last idle event. */
    struct sentences *reader;
    bool more;
} agent_request_t;

bool agent_valid_id(const char *id);
bool agent_has_reply_speech(const agent_t *agent);
const agent_speech_ref_t *agent_current_reply(const agent_t *agent);
bool agent_has_chat(const agent_t *agent);
bool agent_has_speech(const agent_t *agent);
const char *agent_validate(const agent_t *agent, const agent_request_t *request,
                           const agent_frontend_t *frontend);

/* Run one exclusive turn. The caller persists a nonempty out_id, releases the
 * turn and signals AGENT_IDLE, including when only playback failed. */
bool agent_run(const agent_t *agent, const agent_request_t *request,
               const agent_frontend_t *frontend, char out_id[AGENT_ID_SIZE]);

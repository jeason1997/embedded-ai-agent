/* Exercise the real producer and concurrent reply reader. Each barrier
 * orders a specific event, so no test outcome depends on thread speed. */
#define _POSIX_C_SOURCE 200809L
#include "agent.h"

#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum scenario { LIVE, EMPTY, STILL_EMPTY, INTERRUPT, NO_ID, FINAL_ID_ONLY, BUSY };
static const char route[] = "provider-private";
static const agent_speech_ref_t early = {
    .conversation_id = "room", .message_id = "9007199254740993", .question_id = "123",
    .live_context = route,
};
static const agent_speech_ref_t final = {
    .conversation_id = "room", .message_id = "9007199254740994", .question_id = "123",
    .live_context = route,
};
static pthread_barrier_t gate;
static struct {
    enum scenario mode;
    pthread_t producer, worker;
    void (*run)(void *);
    void *ctx;
    agent_speech_ref_t parser;
    unsigned attempts, deltas, streams, retries, plays, errors;
    bool format, confirmed, cancelled, joined;
} turn;

static void rendezvous(void)
{
    int status = pthread_barrier_wait(&gate);
    assert(status == 0 || status == PTHREAD_BARRIER_SERIAL_THREAD);
}

static void *worker(void *unused)
{
    (void)unused;
    turn.run(turn.ctx);
    return NULL;
}

static bool start(void (*run)(void *), void *ctx)
{
    assert(!turn.run);
    ++turn.attempts;
    if (turn.mode == BUSY && turn.attempts <= 2) return false;
    turn.run = run;
    turn.ctx = ctx;
    assert(!pthread_create(&turn.worker, NULL, worker, NULL));
    return true;
}

static void join(void)
{
    assert(!turn.joined && turn.confirmed);
    /* Both the no-ID and the final-only cases poll once the producer
     * has published finished, while its stack is still alive. */
    if (turn.mode == NO_ID || turn.mode == FINAL_ID_ONLY) rendezvous();
    assert(!pthread_join(turn.worker, NULL));
    turn.joined = true;
}

static const agent_speech_ref_t *current_reply(void)
{
    assert(pthread_equal(pthread_self(), turn.producer));
    return turn.parser.message_id[0] ? &turn.parser : NULL;
}

static bool chat(const agent_prompt_t *prompt, char *id, agent_delta_fn emit, void *ctx)
{
    assert(!strcmp(prompt->text, "question"));
    assert(!strcmp(prompt->conversation_id, "room"));
    assert(emit(NULL, ctx) && turn.attempts == 1);
    if (turn.mode != BUSY) rendezvous(); /* prewarm, before any text */
    assert(emit("first", ctx));
    if (turn.mode != BUSY) {
        rendezvous(); /* first delta but still no ID */
        rendezvous(); /* ensure the reader polled while pending */
    }
    strcpy(id, final.conversation_id);
    if (turn.mode == NO_ID) return true;
    if (turn.mode == FINAL_ID_ONLY) {
        turn.parser = final;
        return true;
    }
    if (turn.mode == INTERRUPT) {
        turn.cancelled = true;
    } else {
        turn.parser = early;
        assert(emit("second", ctx));
        if (turn.mode == BUSY) {
            assert(turn.attempts == 2 && !turn.run);
            assert(emit("third", ctx) && turn.attempts == 3);
        }
        /* The worker must see the snapshot, never this later parser value. */
        turn.parser = final;
    }
    rendezvous(); /* published or interrupted */
    rendezvous(); /* live playback before the last delta */
    assert(turn.plays == (turn.mode == LIVE || turn.mode == BUSY ? 1u : 0u));
    assert(emit("last", ctx));
    return true;
}

static bool event(agent_event_t kind, const char *value, void *ctx)
{
    (void)ctx;
    if (kind == AGENT_DELTA) ++turn.deltas;
    if (kind == AGENT_SPEAKING) {
        assert(!turn.format && !turn.confirmed);
        turn.format = true;
    }
    if (kind == AGENT_ASSISTANT) {
        assert(!turn.confirmed && !strcmp(value, final.conversation_id));
        turn.confirmed = true;
    }
    if (kind == AGENT_ERROR) ++turn.errors;
    return true;
}

static bool interrupted(void *ctx)
{
    (void)ctx;
    return turn.cancelled;
}

static bool play(const uint8_t *data, size_t bytes, void *ctx)
{
    (void)ctx;
    assert(data && bytes && turn.format && !turn.cancelled && !turn.plays);
    assert(turn.confirmed == (turn.mode == EMPTY || turn.mode == FINAL_ID_ONLY));
    ++turn.plays;
    return true;
}

static void check_ref(const agent_speech_ref_t *ref, const agent_speech_ref_t *expected)
{
    assert(ref && ref != &turn.parser && ref->live_context == route);
    assert(!strcmp(ref->conversation_id, expected->conversation_id));
    assert(!strcmp(ref->message_id, expected->message_id));
    assert(!strcmp(ref->question_id, expected->question_id));
}

static const char *stream_reply(const agent_synthesis_t *s, agent_reply_poll_fn poll)
{
    assert(s->streaming && !s->produce && s->play_ogg_opus && !s->play);
    assert(!pthread_equal(pthread_self(), turn.producer) && ++turn.streams == 1);
    const agent_speech_ref_t *ref = NULL;
    if (turn.mode != BUSY) {
        assert(!turn.deltas && !s->answer_finished(s->ctx) && !poll(s->ctx, &ref));
        rendezvous();
        rendezvous();
        assert(turn.deltas == 1 && !s->answer_finished(s->ctx) && !poll(s->ctx, &ref));
        rendezvous();
    }
    rendezvous();
    if (turn.mode == NO_ID || turn.mode == FINAL_ID_ONLY) {
        assert(s->answer_finished(s->ctx) && poll(s->ctx, &ref));
        if (turn.mode == NO_ID) assert(!ref);
        else {
            check_ref(ref, &final);
            assert(s->play_ogg_opus((const uint8_t *)"a", 1, s->ctx));
        }
        return NULL;
    }
    assert(!s->answer_finished(s->ctx));
    if (turn.mode == INTERRUPT) {
        assert(s->interrupted(s->ctx));
        assert(!s->play_ogg_opus((const uint8_t *)"a", 1, s->ctx));
    } else {
        assert(poll(s->ctx, &ref));
        check_ref(ref, &early);
        if (turn.mode == LIVE || turn.mode == BUSY)
            assert(s->play_ogg_opus((const uint8_t *)"a", 1, s->ctx));
    }
    rendezvous();
    return NULL;
}

static const char *read_reply(const agent_speech_ref_t *ref, const agent_synthesis_t *s)
{
    assert(turn.mode == EMPTY || turn.mode == STILL_EMPTY);
    assert(turn.joined && turn.confirmed && s->answer_finished(s->ctx) && !s->produce);
    assert(++turn.retries == 1 && !turn.plays);
    check_ref(ref, &final);
    if (turn.mode == EMPTY) assert(s->play_ogg_opus((const uint8_t *)"a", 1, s->ctx));
    return NULL;
}

static const char *never_send_text(const agent_synthesis_t *s)
{
    (void)s;
    abort();
}

static bool accepts(const char *provider) { return !strcmp(provider, "doubao"); }

int main(void)
{
    const agent_chat_t provider = {.name = "doubao", .chat = chat, .current_reply = current_reply};
    const agent_speech_t speech = {.accepts_reply = accepts, .read_reply = read_reply,
        .stream_reply = stream_reply, .synthesize = never_send_text, .ogg_opus_hz = 24000};
    const agent_executor_t executor = {.start = start, .join = join};
    const agent_t agent = {.chat = &provider, .speech = &speech, .executor = &executor};
    const agent_frontend_t frontend = {.event = event, .play_ogg_opus = play, .interrupted = interrupted};
    const agent_request_t request = {.action = AGENT_TEXT, .tts = true, .prompt = {.text = "question", .conversation_id = "room"}};
    alarm(15); /* a regression must fail rather than leave a blocked runner */
    assert(!pthread_barrier_init(&gate, NULL, 2));
    for (enum scenario mode = LIVE; mode <= BUSY; ++mode) {
        memset(&turn, 0, sizeof(turn));
        turn.mode = mode;
        turn.producer = pthread_self();
        char id[AGENT_ID_SIZE];
        assert(agent_run(&agent, &request, &frontend, id) == (mode != NO_ID));
        assert(!strcmp(id, final.conversation_id) && turn.format && turn.confirmed && turn.joined);
        assert(turn.streams == 1 && turn.errors == (mode == NO_ID ? 1u : 0u));
        assert(turn.retries == (mode == EMPTY || mode == STILL_EMPTY ? 1u : 0u));
        assert(turn.plays == (mode == INTERRUPT || mode == NO_ID || mode == STILL_EMPTY ? 0u : 1u));
    }
    assert(!pthread_barrier_destroy(&gate));
    alarm(0);
    puts("Native reply: prewarm, live ID polling, early playback, retry and cancellation passed");
    return 0;
}

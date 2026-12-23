#include "agent.h"
#include "sentences.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

bool agent_valid_id(const char *id)
{
    if (!id) return false;
    for (size_t i = 0; id[i]; ++i) {
        char c = id[i];
        if (i >= AGENT_ID_SIZE - 1 ||
            !((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
              (c >= 'A' && c <= 'Z') || c == '_' || c == '-')) return false;
    }
    return true;
}

bool agent_has_chat(const agent_t *a)
{
    return a && a->chat && a->chat->chat && (!a->chat->configured || a->chat->configured());
}

bool agent_has_speech(const agent_t *a)
{
    return a && a->speech && (!a->speech->configured || a->speech->configured());
}

bool agent_has_reply_speech(const agent_t *a)
{
    return agent_has_speech(a) && a->chat && a->chat->current_reply &&
           a->speech->read_reply && a->speech->accepts_reply &&
           a->speech->accepts_reply(a->chat->name);
}

static bool valid_ref(const agent_speech_ref_t *ref)
{
    return ref && *ref->conversation_id && *ref->message_id &&
           agent_valid_id(ref->conversation_id) && agent_valid_id(ref->message_id) &&
           agent_valid_id(ref->question_id);
}

static bool passthrough(const agent_t *a, const agent_frontend_t *f)
{
    return f->play_ogg_opus && a->speech->ogg_opus_hz;
}

const agent_speech_ref_t *agent_current_reply(const agent_t *a)
{
    if (!agent_has_reply_speech(a)) return NULL;
    const agent_speech_ref_t *ref = a->chat->current_reply();
    return valid_ref(ref) ? ref : NULL;
}

const char *agent_validate(const agent_t *a, const agent_request_t *r, const agent_frontend_t *f)
{
    if (!a || !r || !f || !f->event) return "缺少交互接口";
    if (r->action != AGENT_SPEAK && !agent_has_chat(a)) return "请在设备上配置对话服务";
    const agent_prompt_t *p = &r->prompt;
    if (p->conversation_id && !agent_valid_id(p->conversation_id)) return "会话 ID 无效";
    if (r->action != AGENT_TEXT && r->action != AGENT_SPEAK && r->action != AGENT_VOICE)
        return "未知操作";
    if (p->text && strlen(p->text) > AGENT_TEXT_MAX) return "文字过长";
    if (r->more && !r->reader) return "缺少连续朗读状态";
    bool by_id = r->action == AGENT_SPEAK ? r->speech_ref.message_id[0] != 0 :
                 r->tts && agent_has_reply_speech(a);
    if (r->action == AGENT_SPEAK && by_id) {
        if (!agent_has_reply_speech(a) || !valid_ref(&r->speech_ref) ||
            (p->text && *p->text) || r->reader) return "不支持此回复标识";
    } else if (r->action != AGENT_VOICE && (!p->text || !p->text[0])) return "缺少文字";
    if (p->image_url) {
        if (r->action != AGENT_TEXT || !a->chat->image) return "当前请求不支持图片输入";
        if (strncmp(p->image_url, "https://", 8) || !p->image_url[8] ||
            strchr("/?:#@", p->image_url[8]) ||
            strlen(p->image_url) > AGENT_IMAGE_MAX || strpbrk(p->image_url, " \t\r\n"))
            return "请提供有效的 HTTPS 图片地址";
    }
    if (r->action == AGENT_VOICE && (!agent_has_speech(a) || !a->speech->recognize || !f->capture))
        return "未启用语音识别";
    if ((r->tts || r->action == AGENT_SPEAK) &&
        (!agent_has_speech(a) || (!by_id && !a->speech->synthesize) ||
         (!f->play && !passthrough(a, f))))
        return "未启用语音合成";
    if (!by_id && r->tts && r->action != AGENT_SPEAK &&
        (!a->spool || !a->spool->begin || !a->spool->append || !a->spool->read))
        return "缺少语音缓存";
    return NULL;
}

typedef struct {
    const agent_t *agent;
    const agent_frontend_t *frontend;
    const agent_spool_t *spool;
    const agent_request_t *manual;
    bool by_id;
    agent_speech_ref_t ref; /* immutable snapshot while the worker is running */
    atomic_bool ref_ready;
    atomic_size_t bytes;
    atomic_bool finished;
    atomic_bool aborted;
    bool background;
    const char *error;
    /* Owned by the audio consumer until join. */
    const char *speech_error;
    bool delivered;
} turn_t;

static bool event(turn_t *t, agent_event_t kind, const char *value)
{
    return t->frontend->event(kind, value, t->frontend->ctx);
}

static bool capture(agent_pcm_fn sink, void *sink_ctx, void *ctx)
{
    turn_t *t = ctx;
    return event(t, AGENT_LISTENING, NULL) &&
           t->frontend->capture(sink, sink_ctx, t->frontend->ctx);
}

static bool partial(const char *text, void *ctx)
{
    return event(ctx, AGENT_PARTIAL, text);
}

static bool interrupted(void *ctx)
{
    turn_t *t = ctx;
    return atomic_load(&t->aborted) || (t->frontend->interrupted &&
           t->frontend->interrupted(t->frontend->ctx));
}

static bool play(const int16_t *samples, size_t count, void *ctx)
{
    turn_t *t = ctx;
    if (interrupted(t) || !t->frontend->play(samples, count, t->frontend->ctx)) return false;
    t->delivered = true;
    return true;
}

static bool play_ogg_opus(const uint8_t *data, size_t bytes, void *ctx)
{
    turn_t *t = ctx;
    if (interrupted(t) || !t->frontend->play_ogg_opus(data, bytes, t->frontend->ctx)) return false;
    /* Once any stream bytes reached the frontend, never splice in a retry. */
    if (bytes) t->delivered = true;
    return true;
}

/* Feed a single synthesis session, with the same UTF-8 and formatting
 * rules for a manual read-aloud and a concurrent chat response. */
static bool produce(agent_delta_fn write, void *writer, void *ctx)
{
    turn_t *t = ctx;
    sentences_t st = { .speak = write, .ctx = writer };
    if (t->manual) {
        const agent_request_t *r = t->manual;
        sentences_t *reader = r->reader ? r->reader : &st;
        reader->speak = write;
        reader->ctx = writer;
        bool ok = sentences_append(reader, r->prompt.text) &&
                  (r->more || sentences_finish(reader));
        /* Never retain a pointer to a synthesizer's stack between requests. */
        reader->speak = NULL;
        reader->ctx = NULL;
        return ok;
    }
    size_t off = 0;
    char chunk[193];
    while (!interrupted(t)) {
        bool finished = atomic_load(&t->finished);
        size_t n = atomic_load(&t->bytes) - off;
        if (!n) {
            if (finished) return sentences_finish(&st);
            if (!write(NULL, writer)) return false;
            continue;
        }
        if (n >= sizeof(chunk)) n = sizeof(chunk) - 1;
        if (!t->spool->read(off, chunk, n)) return false;
        n = utf8_complete_prefix(chunk, n);
        if (!n) return false;
        chunk[n] = 0;
        if (!sentences_append(&st, chunk)) return false;
        off += n;
    }
    return false;
}

static bool poll_reply(void *ctx, const agent_speech_ref_t **out)
{
    turn_t *t = ctx;
    bool finished = atomic_load(&t->finished);
    *out = atomic_load(&t->ref_ready) ? &t->ref : NULL;
    return *out || finished;
}

static bool answer_finished(void *ctx)
{
    return atomic_load(&((turn_t *)ctx)->finished);
}

static void playback(void *ctx)
{
    turn_t *t = ctx;
    if (interrupted(t)) return;
    if (t->manual && !event(t, AGENT_SPEAKING, NULL)) {
        t->speech_error = "音频输出已断开";
        return;
    }
    bool encoded = passthrough(t->agent, t->frontend);
    agent_synthesis_t stream = {
        .streaming = !t->manual,
        .produce = t->by_id ? NULL : produce, .interrupted = interrupted, .ctx = t,
        .play = encoded ? NULL : play, .play_ogg_opus = encoded ? play_ogg_opus : NULL,
        .answer_finished = answer_finished,
    };
    const agent_speech_t *speech = t->agent->speech;
    if (!t->by_id) t->speech_error = speech->synthesize(&stream);
    else if (!t->manual && speech->stream_reply && !atomic_load(&t->finished))
        t->speech_error = speech->stream_reply(&stream, poll_reply);
    else if (t->manual || atomic_load(&t->ref_ready))
        t->speech_error = speech->read_reply(&t->ref, &stream);
}

static void start_speech(turn_t *t)
{
    const agent_executor_t *executor = t->agent->executor;
    if (!t->background && executor && executor->start && executor->join) {
        t->background = executor->start(playback, t);
    }
}

static bool delta(const char *text, void *ctx)
{
    turn_t *t = ctx;
    bool speak = (t->spool || t->by_id) && !interrupted(t);
    /* A chat transport may notify us once its own connection is established.
     * Overlap speech setup with the model's time to first token. */
    if (!text) {
        if (speak && (!t->by_id || t->agent->speech->stream_reply)) start_speech(t);
        return true;
    }
    if (!*text) return true;
    if (!event(t, AGENT_DELTA, text)) return false;
    size_t len = strlen(text);
    if (speak) {
        if (t->spool && !t->spool->append(text, len)) {
            t->error = "写入语音缓存失败";
            return false;
        }
        bool first = atomic_load(&t->bytes) == 0;
        if (first && !event(t, AGENT_SPEAKING, NULL)) return false;
        if (t->by_id) {
            /* Publish only after the frontend has received its format.
             * Never let the worker read the provider's mutable chat parser. */
            if (!atomic_load(&t->ref_ready)) {
                const agent_speech_ref_t *ref = agent_current_reply(t->agent);
                if (ref) {
                    t->ref = *ref;
                    atomic_store(&t->ref_ready, true);
                }
            }
            /* A busy heap at headers/first delta can recover mid-answer. */
            if (!t->background && atomic_load(&t->ref_ready)) start_speech(t);
        } else if (first) start_speech(t);
    }
    /* The consumer cannot send audio before the format event and append. */
    atomic_fetch_add(&t->bytes, len);
    return true;
}

static bool run(turn_t *t, const agent_request_t *r, char *id)
{
    if (r->action == AGENT_SPEAK) {
        t->manual = r;
        t->by_id = r->speech_ref.message_id[0] != 0;
        t->ref = r->speech_ref;
        playback(t);
        return !t->speech_error || interrupted(t);
    }
    agent_prompt_t p = r->prompt;
    if (!p.conversation_id) p.conversation_id = "";
    char *utterance = NULL;
    if (r->action == AGENT_VOICE) {
        static const char prefix[] = "请用简洁、自然的口语直接回答，适合语音播报。不要使用 Markdown、代码块、列表、表情符号或链接。\n用户说：";
        enum { CAP = 1024 };
        utterance = malloc(sizeof(prefix) - 1 + CAP);
        if (!utterance) {
            t->error = "语音输入内存不足";
            return false;
        }
        memcpy(utterance, prefix, sizeof(prefix));
        char *transcript = utterance + sizeof(prefix) - 1;
        t->error = t->agent->speech->recognize(capture, partial, t, transcript, CAP);
        if (t->error || !*transcript || !event(t, AGENT_TRANSCRIPT, transcript)) {
            free(utterance);
            return false;
        }
        p.text = utterance;
    }

    bool ok = event(t, AGENT_THINKING, NULL);
    if (ok && t->spool && !t->spool->begin()) {
        t->error = "无法初始化语音缓存，请检查分区表";
        ok = false;
    }
    char received[AGENT_ID_SIZE] = "";
    if (ok && t->agent->exchange)
        ok = t->agent->exchange(t->agent->chat, &p, received, delta, interrupted, t);
    else if (ok)
        ok = t->agent->chat->chat(&p, received, delta, t);
    free(utterance);
    ok = ok && atomic_load(&t->bytes) && agent_valid_id(received);
    if (ok) {
        strcpy(id, received);
        if (t->by_id && !atomic_load(&t->ref_ready)) {
            const agent_speech_ref_t *ref = agent_current_reply(t->agent);
            if (ref && !strcmp(id, ref->conversation_id)) {
                t->ref = *ref;
                atomic_store(&t->ref_ready, true);
            }
        }
        ok = event(t, AGENT_ASSISTANT, id);
    }
    if (!ok) atomic_store(&t->aborted, true);
    atomic_store(&t->finished, true);
    if (t->background) t->agent->executor->join();
    if (!ok || !r->tts || interrupted(t)) return ok;
    if (t->by_id) {
        /* Never silently retransmit the answer as text, even on failure. */
        const agent_speech_ref_t *ref = agent_current_reply(t->agent);
        if (!ref || strcmp(id, ref->conversation_id)) {
            t->speech_error = "未获取回复标识，无法按消息朗读";
            return false;
        }
        t->ref = *ref;
        atomic_store(&t->ref_ready, true);
    }
    /* A native read started during generation can end successfully before
     * the service has published any audio. Try the confirmed ID once in
     * that case, just as for a failed background connection. Never replay
     * a partial stream or fall back to reading the answer text. */
    if (!t->background || (!t->delivered && (t->speech_error || t->by_id))) playback(t);
    return !t->speech_error || interrupted(t);
}

bool agent_run(const agent_t *a, const agent_request_t *r, const agent_frontend_t *f,
               char out_id[AGENT_ID_SIZE])
{
    out_id[0] = 0;
    turn_t t = { .agent = a, .frontend = f };
    t.error = agent_validate(a, r, f);
    if (!t.error) {
        t.by_id = r->tts && r->action != AGENT_SPEAK && agent_has_reply_speech(a);
        t.spool = r->tts && !t.by_id && r->action != AGENT_SPEAK ? a->spool : NULL;
        if (run(&t, r, out_id)) return true;
    }
    if (f && f->event) {
        const char *error = t.error ? t.error : t.speech_error;
        event(&t, AGENT_ERROR, error ? error : "对话失败，请检查网络和服务配置");
    }
    return false;
}

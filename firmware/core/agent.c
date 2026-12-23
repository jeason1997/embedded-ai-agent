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

const char *agent_validate(const agent_t *a, const agent_request_t *r, const agent_frontend_t *f)
{
    if (!a || !r || !f || !f->event) return "缺少交互接口";
    if (r->action != AGENT_SPEAK && !agent_has_chat(a)) return "请在设备上配置对话服务";
    const agent_prompt_t *p = &r->prompt;
    if (p->conversation_id && !agent_valid_id(p->conversation_id)) return "会话 ID 无效";
    if (r->action != AGENT_TEXT && r->action != AGENT_SPEAK && r->action != AGENT_VOICE)
        return "未知操作";
    if (p->text && strlen(p->text) > AGENT_TEXT_MAX) return "文字过长";
    if (r->action != AGENT_VOICE && (!p->text || !p->text[0])) return "缺少文字";
    if (p->image_url) {
        if (r->action != AGENT_TEXT || !a->chat->image) return "当前请求不支持图片输入";
        if (strncmp(p->image_url, "https://", 8) || !p->image_url[8] ||
            strchr("/?:#@", p->image_url[8]) ||
            strlen(p->image_url) > AGENT_IMAGE_MAX || strpbrk(p->image_url, " \t\r\n"))
            return "请提供有效的 HTTPS 图片地址";
    }
    if (r->action == AGENT_VOICE && (!agent_has_speech(a) || !a->speech->recognize || !f->capture))
        return "未启用语音识别";
    if ((r->tts || r->action == AGENT_SPEAK) && (!agent_has_speech(a) || !a->speech->synthesize || !f->play))
        return "未启用语音合成";
    if (r->tts && r->action != AGENT_SPEAK &&
        (!a->spool || !a->spool->begin || !a->spool->append || !a->spool->read))
        return "缺少语音缓存";
    return NULL;
}

typedef struct {
    const agent_t *agent;
    const agent_frontend_t *frontend;
    const agent_spool_t *spool;
    const char *manual;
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

/* Feed a single synthesis session, with the same UTF-8 and formatting
 * rules for a manual read-aloud and a concurrent chat response. */
static bool produce(agent_delta_fn write, void *writer, void *ctx)
{
    turn_t *t = ctx;
    sentences_t st = { .speak = write, .ctx = writer };
    if (t->manual) {
        return sentences_append(&st, t->manual) && sentences_finish(&st);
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

static void playback(void *ctx)
{
    turn_t *t = ctx;
    if (interrupted(t)) return;
    if (t->manual && !event(t, AGENT_SPEAKING, NULL)) {
        t->speech_error = "音频输出已断开";
        return;
    }
    agent_synthesis_t stream = {
        .produce = produce, .interrupted = interrupted, .play = play, .ctx = t,
    };
    t->speech_error = t->agent->speech->synthesize(&stream);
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
    bool speak = t->spool && !interrupted(t);
    /* A chat transport may notify us once its own connection is established.
     * Overlap speech setup with the model's time to first token. */
    if (!text) {
        if (speak) start_speech(t);
        return true;
    }
    if (!*text) return true;
    if (!event(t, AGENT_DELTA, text)) return false;
    size_t len = strlen(text);
    if (speak) {
        if (!t->spool->append(text, len)) {
            t->error = "写入语音缓存失败";
            return false;
        }
        if (!atomic_load(&t->bytes)) {
            if (!event(t, AGENT_SPEAKING, NULL)) return false;
            start_speech(t);
        }
    }
    /* The consumer cannot send PCM before the format event and append. */
    atomic_fetch_add(&t->bytes, len);
    return true;
}

static bool run(turn_t *t, const agent_request_t *r, char *id)
{
    if (r->action == AGENT_SPEAK) {
        t->manual = r->prompt.text;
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
    if (ok) ok = t->agent->chat->chat(&p, received, delta, t);
    free(utterance);
    ok = ok && atomic_load(&t->bytes) && agent_valid_id(received);
    if (ok) {
        strcpy(id, received);
        ok = event(t, AGENT_ASSISTANT, id);
    }
    if (!ok) atomic_store(&t->aborted, true);
    atomic_store(&t->finished, true);
    if (t->background) t->agent->executor->join();
    if (!ok || !r->tts || interrupted(t)) return ok;
    /* A failed overlapping TLS setup can be retried after freeing chat
     * resources. Never replay speech once even one PCM frame was delivered. */
    if (!t->background || (t->speech_error && !t->delivered)) playback(t);
    return !t->speech_error || interrupted(t);
}

bool agent_run(const agent_t *a, const agent_request_t *r, const agent_frontend_t *f,
               char out_id[AGENT_ID_SIZE])
{
    out_id[0] = 0;
    turn_t t = { .agent = a, .frontend = f };
    t.error = agent_validate(a, r, f);
    if (!t.error) {
        t.spool = r->tts ? a->spool : NULL;
        if (run(&t, r, out_id)) return true;
    }
    if (f && f->event) {
        const char *error = t.error ? t.error : t.speech_error;
        event(&t, AGENT_ERROR, error ? error : "对话失败，请检查网络和服务配置");
    }
    return false;
}

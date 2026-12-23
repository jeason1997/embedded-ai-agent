#include "agent.h"
#include "sentences.h"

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
    size_t bytes;
    const char *error;
    bool speaking;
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

static bool delta(const char *text, void *ctx)
{
    turn_t *t = ctx;
    if (!event(t, AGENT_DELTA, text)) return false;
    size_t len = strlen(text);
    if (t->spool && !t->spool->append(text, len)) {
        t->error = "写入语音缓存失败";
        return false;
    }
    t->bytes += len;
    return true;
}

static bool speak(const char *sentence, void *ctx)
{
    turn_t *t = ctx;
    if (!t->speaking && !event(t, AGENT_SPEAKING, NULL)) return false;
    t->speaking = true;
    t->error = t->agent->speech->synthesize(sentence, t->frontend->play, t->frontend->ctx);
    return !t->error;
}

/* Read bounded UTF-8 chunks only after chat has released its connection. */
static bool playback(turn_t *t, const char *text)
{
    sentences_t st = { .speak = speak, .ctx = t };
    if (text) {
        if (!sentences_append(&st, text)) return false;
    } else {
        char chunk[193];
        for (size_t off = 0; off < t->bytes;) {
            size_t n = t->bytes - off;
            if (n >= sizeof(chunk)) n = sizeof(chunk) - 1;
            if (!t->spool->read(off, chunk, n)) {
                t->error = "读取语音缓存失败";
                return false;
            }
            n = utf8_complete_prefix(chunk, n);
            if (!n) return false;
            chunk[n] = 0;
            if (!sentences_append(&st, chunk)) return false;
            off += n;
        }
    }
    return sentences_finish(&st) && t->speaking;
}

static bool run(turn_t *t, const agent_request_t *r, char *id)
{
    if (r->action == AGENT_SPEAK) return playback(t, r->prompt.text);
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
    if (!ok || !t->bytes || !agent_valid_id(received)) return false;
    strcpy(id, received);
    if (!event(t, AGENT_ASSISTANT, id)) return false;
    return !r->tts || playback(t, NULL);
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
    if (f && f->event) event(&t, AGENT_ERROR, t.error ? t.error :
        (t.speaking || (r && r->action == AGENT_SPEAK) ? "语音播放失败" : "对话失败，请检查网络和服务配置"));
    return false;
}

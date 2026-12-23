/* Offline core tests. All callbacks are local, with no device or network I/O. */
#include "agent.h"
#include "sentences.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The validator checks which function pointers are installed. Any attempt
 * to call one during validation is a test failure. */
static bool unexpected_chat(const agent_prompt_t *p, char *id, agent_delta_fn emit, void *ctx)
{
    (void)p; (void)id; (void)emit; (void)ctx;
    abort();
}

static bool unexpected_event(agent_event_t kind, const char *value, void *ctx)
{
    (void)kind; (void)value; (void)ctx;
    abort();
}

static const char *unexpected_tts(const agent_synthesis_t *stream)
{
    (void)stream;
    abort();
}

static bool unexpected_play(const int16_t *pcm, size_t samples, void *ctx)
{
    (void)pcm; (void)samples; (void)ctx;
    abort();
}

static bool missing_config(void)
{
    return false;
}

static const agent_speech_ref_t *reply_fixture;

static const agent_speech_ref_t *current_reply_fixture(void)
{
    return reply_fixture;
}

static bool accepts_reply(const char *provider)
{
    return provider && !strcmp(provider, "doubao");
}

static const char *unexpected_read_reply(const agent_speech_ref_t *ref,
                                         const agent_synthesis_t *stream)
{
    (void)ref; (void)stream;
    abort();
}

static void check_reply_validation(void)
{
    static const agent_speech_ref_t valid = {
        .conversation_id = "123", .message_id = "9007199254740993", .question_id = "456"
    };
    static const agent_speech_ref_t invalid[] = {
        {.message_id = "456"},
        {.conversation_id = "123"},
        {.conversation_id = "a b", .message_id = "456"},
        {.conversation_id = "123", .message_id = "4/5"},
        {.conversation_id = "123", .message_id = "456", .question_id = "7\n8"},
    };
    agent_chat_t chat = {.name = "doubao", .chat = unexpected_chat,
                         .current_reply = current_reply_fixture};
    agent_speech_t speech = {.accepts_reply = accepts_reply, .read_reply = unexpected_read_reply};
    agent_t agent = {.chat = &chat, .speech = &speech};
    agent_frontend_t frontend = {.event = unexpected_event, .play = unexpected_play};
    agent_request_t request = {.action = AGENT_SPEAK, .speech_ref = valid};

    /* Manual replay works even if no turn is active and text TTS is absent. */
    assert(agent_has_reply_speech(&agent) && !agent_current_reply(&agent));
    assert(!agent_validate(&agent, &request, &frontend));
    reply_fixture = &valid;
    assert(agent_current_reply(&agent) == &valid);
    request.speech_ref.question_id[0] = 0;
    assert(!agent_validate(&agent, &request, &frontend));
    speech.synthesize = unexpected_tts;
    request.prompt.text = "全文";
    assert(agent_validate(&agent, &request, &frontend));
    request.prompt.text = NULL;
    sentences_t reader = {0};
    request.reader = &reader;
    assert(agent_validate(&agent, &request, &frontend));
    request.reader = NULL;
    for (size_t i = 0; i < sizeof(invalid) / sizeof(*invalid); ++i) {
        reply_fixture = &invalid[i];
        request.speech_ref = invalid[i];
        assert(!agent_current_reply(&agent));
        assert(agent_validate(&agent, &request, &frontend));
    }

    reply_fixture = &valid;
    request.speech_ref = valid;
    chat.name = "qwen";
    assert(!agent_has_reply_speech(&agent) && !agent_current_reply(&agent));
    assert(agent_validate(&agent, &request, &frontend));
    chat.name = "doubao";
    speech.configured = missing_config;
    assert(!agent_has_reply_speech(&agent) && !agent_current_reply(&agent));
    assert(agent_validate(&agent, &request, &frontend));
    speech.configured = NULL;

    /* An automatic read obtains the ID later, without a text spool. */
    reply_fixture = NULL;
    speech.synthesize = NULL;
    request = (agent_request_t){.action = AGENT_TEXT, .prompt = {.text = "你好"}, .tts = true};
    assert(!agent_validate(&agent, &request, &frontend));
    chat.current_reply = NULL;
    assert(!agent_has_reply_speech(&agent) && agent_validate(&agent, &request, &frontend));
    chat.current_reply = current_reply_fixture;
    speech.read_reply = NULL;
    assert(!agent_has_reply_speech(&agent) && agent_validate(&agent, &request, &frontend));
}

/* Run the executor inline to make an early read finish before confirmation.
 * The provider publishes a different final ID after its first delta. */
static const agent_speech_ref_t early_ref = {"123", "901", "456", NULL};
static const agent_speech_ref_t final_ref = {"123", "902", "456", NULL};
enum read_case { RETRY, STILL_SILENT, ALREADY_PLAYED, CANCELLED, MANUAL, NO_EXECUTOR };
enum audio_path { PCM_CLIENT, PCM_PROVIDER, OPUS };
static struct {
    enum read_case mode;
    enum audio_path path;
    unsigned reads, plays;
    size_t received;
    bool confirmed, joined, interrupted;
} turn;

static bool reply_chat(const agent_prompt_t *p, char *id, agent_delta_fn emit, void *ctx)
{
    assert(p->text && turn.mode != MANUAL);
    reply_fixture = &early_ref;
    assert(emit("answer", ctx));
    assert(turn.reads == (turn.mode == NO_EXECUTOR ? 0u : 1u));
    reply_fixture = &final_ref;
    strcpy(id, final_ref.conversation_id);
    return true;
}

static bool reply_event(agent_event_t kind, const char *value, void *ctx)
{
    (void)ctx;
    assert(kind != AGENT_ERROR);
    if (kind == AGENT_ASSISTANT) {
        assert(!turn.confirmed && !strcmp(value, final_ref.conversation_id));
        turn.confirmed = true;
    }
    return true;
}

static bool reply_play(const int16_t *pcm, size_t count, void *ctx)
{
    (void)ctx;
    assert(turn.path != OPUS && pcm && count == 1);
    turn.plays++;
    return true;
}

/* Opaque test bytes exercise arbitrary splits, including embedded zeroes. */
static const uint8_t encoded[] = {'O', 'g', 'g', 'S', 0, 2, 0xff};
static bool reply_opus(const uint8_t *data, size_t count, void *ctx)
{
    assert(ctx == &turn && turn.path == OPUS && !turn.interrupted);
    assert(count && count <= sizeof(encoded) - turn.received);
    assert(!memcmp(data, encoded + turn.received, count));
    turn.received += count;
    if (turn.received == sizeof(encoded)) turn.plays++;
    return true;
}

static bool reply_interrupted(void *ctx)
{
    (void)ctx;
    return turn.interrupted;
}

static bool run_early(void (*run)(void *), void *ctx)
{
    assert(!turn.confirmed && !turn.reads);
    run(ctx);
    return true;
}

static void join_early(void)
{
    assert(!turn.joined && turn.reads == 1);
    turn.joined = true;
}

static const char *read_by_id(const agent_speech_ref_t *ref, const agent_synthesis_t *stream)
{
    assert(!stream->produce && !turn.interrupted);
    bool early = !turn.confirmed && turn.mode != MANUAL;
    const agent_speech_ref_t *expected = early ? &early_ref : &final_ref;
    assert(!strcmp(ref->conversation_id, expected->conversation_id));
    assert(!strcmp(ref->message_id, expected->message_id));
    assert(!strcmp(ref->question_id, expected->question_id));
    if (++turn.reads > 1)
        assert(turn.reads == 2 && turn.confirmed && turn.joined && !turn.plays);
    assert(!!stream->play_ogg_opus == (turn.path == OPUS));
    assert(!!stream->play == (turn.path != OPUS));
    if (turn.mode == CANCELLED) {
        turn.interrupted = true;
        if (stream->play_ogg_opus) assert(!stream->play_ogg_opus(encoded, 1, stream->ctx));
    }
    if (turn.mode == ALREADY_PLAYED || turn.mode == MANUAL ||
        (turn.mode == RETRY && turn.reads == 2)) {
        if (stream->play_ogg_opus) {
            assert(stream->play_ogg_opus(encoded, 1, stream->ctx));
            assert(stream->play_ogg_opus(encoded + 1, sizeof(encoded) - 1, stream->ctx));
        } else {
            const int16_t sample = 1;
            assert(stream->play(&sample, 1, stream->ctx));
        }
    }
    return NULL;
}

static void check_reply_retry(enum read_case mode, enum audio_path path)
{
    const agent_chat_t chat = {.name = "doubao", .chat = reply_chat,
                               .current_reply = current_reply_fixture};
    const agent_speech_t speech = {.accepts_reply = accepts_reply, .read_reply = read_by_id,
                                   .synthesize = unexpected_tts,
                                   .ogg_opus_hz = path == PCM_PROVIDER ? 0 : 24000};
    const agent_executor_t executor = {.start = run_early, .join = join_early};
    const agent_t agent = {.chat = &chat, .speech = &speech,
                           .executor = mode == NO_EXECUTOR ? NULL : &executor};
    const agent_frontend_t frontend = {.event = reply_event, .play = reply_play,
                                       .play_ogg_opus = path == PCM_CLIENT ? NULL : reply_opus,
                                       .interrupted = reply_interrupted, .ctx = &turn};
    agent_request_t request = {.action = AGENT_TEXT, .tts = true, .prompt = {.text = "question"}};
    if (mode == MANUAL)
        request = (agent_request_t){.action = AGENT_SPEAK, .speech_ref = final_ref, .tts = true};
    char id[AGENT_ID_SIZE];
    memset(&turn, 0, sizeof(turn));
    turn.mode = mode;
    turn.path = path;
    reply_fixture = NULL;
    assert(agent_run(&agent, &request, &frontend, id));
    assert(turn.confirmed == (mode != MANUAL));
    assert(turn.joined == (mode != MANUAL && mode != NO_EXECUTOR));
    assert(turn.reads == (mode == RETRY || mode == STILL_SILENT ? 2u : 1u));
    assert(turn.plays == (mode == ALREADY_PLAYED || mode == RETRY || mode == MANUAL ? 1u : 0u));
    assert(turn.received == (path == OPUS ? turn.plays * sizeof(encoded) : 0));
    reply_fixture = NULL;
}

static void check_validation(void)
{
    assert(agent_valid_id("") && agent_valid_id("ABC_09-a"));
    assert(!agent_valid_id(NULL) && !agent_valid_id("a/b") && !agent_valid_id("a\r\n"));
    char id[AGENT_ID_SIZE + 1];
    memset(id, 'z', sizeof(id) - 1);
    id[AGENT_ID_SIZE] = 0;
    assert(!agent_valid_id(id));
    id[AGENT_ID_SIZE - 1] = 0;
    assert(agent_valid_id(id));

    agent_chat_t chat = {.chat = unexpected_chat};
    agent_t agent = {.chat = &chat};
    agent_frontend_t frontend = {.event = unexpected_event};
    agent_request_t request = {.action = AGENT_TEXT, .prompt = {.text = "你好"}};
    assert(!agent_validate(&agent, &request, &frontend));
    chat.configured = missing_config;
    assert(!agent_has_chat(&agent) && agent_validate(&agent, &request, &frontend));
    chat.configured = NULL;
    assert(agent_has_chat(&agent) && !agent_has_speech(&agent));
    assert(agent_validate(NULL, &request, &frontend));
    assert(agent_validate(&agent, NULL, &frontend));
    assert(agent_validate(&agent, &request, NULL));
    request.prompt.conversation_id = "bad id";
    assert(agent_validate(&agent, &request, &frontend));
    request.prompt.conversation_id = id;
    request.action = (agent_action_t)99;
    assert(agent_validate(&agent, &request, &frontend));
    request.action = AGENT_TEXT;
    request.prompt.text = "";
    assert(agent_validate(&agent, &request, &frontend));
    char text[AGENT_TEXT_MAX + 2];
    memset(text, 'a', sizeof(text) - 1);
    text[AGENT_TEXT_MAX + 1] = 0;
    request.prompt.text = text;
    assert(agent_validate(&agent, &request, &frontend));
    text[AGENT_TEXT_MAX] = 0;
    assert(!agent_validate(&agent, &request, &frontend));

    request.prompt.image_url = "https://example.org/photo.jpg";
    assert(agent_validate(&agent, &request, &frontend));
    chat.image = true;
    assert(!agent_validate(&agent, &request, &frontend));
    const char *bad_images[] = {
        "http://example.org/x", "https://", "https:///x", "https://?x", "https://#x",
        "https://example.org/a b", "https://example.org/x\n",
    };
    for (size_t i = 0; i < sizeof(bad_images) / sizeof(*bad_images); ++i) {
        request.prompt.image_url = bad_images[i];
        assert(agent_validate(&agent, &request, &frontend));
    }
    char url[AGENT_IMAGE_MAX + 2] = "https://example.org/";
    size_t prefix = strlen(url);
    memset(url + prefix, 'x', sizeof(url) - prefix - 1);
    request.prompt.image_url = url;
    assert(agent_validate(&agent, &request, &frontend));
    url[AGENT_IMAGE_MAX] = 0;
    assert(!agent_validate(&agent, &request, &frontend));

    request.prompt.image_url = NULL;
    request.action = AGENT_VOICE;
    assert(agent_validate(&agent, &request, &frontend));
    request.action = AGENT_SPEAK;
    assert(agent_validate(&agent, &request, &frontend));
    agent_speech_t speech = {.synthesize = unexpected_tts};
    agent.speech = &speech;
    assert(agent_validate(&agent, &request, &frontend));
    frontend.play_ogg_opus = reply_opus;
    assert(agent_validate(&agent, &request, &frontend));
    speech.ogg_opus_hz = 24000;
    assert(!agent_validate(&agent, &request, &frontend));
    frontend.play_ogg_opus = NULL;
    frontend.play = unexpected_play;
    assert(!agent_validate(&agent, &request, &frontend));
    speech.configured = missing_config;
    assert(!agent_has_speech(&agent) && agent_validate(&agent, &request, &frontend));
    speech.configured = NULL;
    request.action = AGENT_TEXT;
    request.tts = true;
    assert(agent_validate(&agent, &request, &frontend));
    agent_spool_t incomplete = {0};
    agent.spool = &incomplete;
    assert(agent_validate(&agent, &request, &frontend));
}

typedef struct {
    char text[2048];
    size_t bytes;
    size_t count;
} result_t;

static bool collect(const char *value, void *ctx)
{
    result_t *result = ctx;
    if (!result) return false;
    size_t n = strlen(value);
    assert(n && n <= SENTENCE_MAX && n == utf8_complete_prefix(value, n));
    assert(value[0] != ' ' && value[n - 1] != ' ');
    assert(result->bytes + n < sizeof(result->text));
    memcpy(result->text + result->bytes, value, n + 1);
    result->bytes += n;
    result->count++;
    return true;
}

/* Try every input width. Carry incomplete UTF-8 tails forward the way the
 * firmware reader does, so even a one-byte read never hands the parser a
 * partial character. Markdown markers may split at any position. */
static void check_filtered(const char *source, const char *expected)
{
    size_t len = strlen(source);
    char chunk[2048];
    assert(len && len < sizeof(chunk));
    for (size_t width = 1; width <= len; ++width) {
        result_t result = {0};
        sentences_t st = {.speak = collect, .ctx = &result};
        size_t consumed = 0;
        for (size_t seen = 0; seen < len;) {
            seen += len - seen < width ? len - seen : width;
            size_t n = utf8_complete_prefix(source + consumed, seen - consumed);
            if (!n) continue;
            memcpy(chunk, source + consumed, n);
            chunk[n] = 0;
            assert(sentences_append(&st, chunk));
            consumed += n;
        }
        assert(consumed == len && sentences_finish(&st) && sentences_finish(&st));
        if (strcmp(result.text, expected)) {
            fprintf(stderr, "Markdown width %zu: expected <%s>, got <%s>\n",
                    width, expected, result.text);
            abort();
        }
    }
}

static void check_markdown(void)
{
    check_filtered("# 概览\n### **设置**\r\n> *板载*麦克风。\n"
                   "- 开机\n* 录音\n+ 播放\n1. 停止\n12. 退出\n",
                   "概览设置板载麦克风。开机录音播放停止退出");
    check_filtered("C# and **C#**\n-42 is negative\n- 温度为 -18 度。",
                   "C# and C#-42 is negative温度为 -18 度。");
    check_filtered("参阅[安装指南](https://example.org/doc?q=1#p)继续。\n"
                   "![不读图注](https://example.org/example.png)\n"
                   "https://example.org/hidden?a=1&b=2\nhttp://example.org/\n结束。",
                   "参阅安装指南继续。结束。");
    check_filtered("请跳过`print('不要读！')`这段。\n"
                   "```python\r\nprint('静音')\r\n~~~\r\n```\r\n"
                   "有效。\n~~~c\nint x = -42;\n~~~\n尾声。",
                   "请跳过这段。有效。尾声。");
    check_filtered("前文。\n```js\n不要读。\n后面的行也不要读", "前文。");
    check_filtered("~~~\n没有闭合的代码块", "");
    check_filtered("```\n代码。\n```\n`内联代码`", "");

    /* Force many sentence lengths and flash reads inside a single code line.
     * Only the prose on either side may reach the sentence callback. */
    char source[1500] = "开头。\n```text\n";
    for (int i = 0; i < 100; ++i) strcat(source, "aé中😀z");
    strcat(source, "\n```\n仍然可读。");
    check_filtered(source, "开头。仍然可读。");
}

static void check_sentences(void)
{
    const char *mixed = "aé中😀z";
    const size_t prefixes[] = {0, 1, 1, 3, 3, 3, 6, 6, 6, 6, 10, 11};
    for (size_t n = 0; n <= strlen(mixed); n++) {
        assert(utf8_complete_prefix(mixed, n) == prefixes[n]);
    }
    result_t result = {0};
    sentences_t st = {.speak = collect, .ctx = &result};
    assert(sentences_append(&st, "   **你好** \t`世界`\r\n\n（测试）！  甲，"));
    assert(result.count == 2);
    assert(sentences_append(&st, "乙。\n **\t"));
    assert(sentences_finish(&st) && sentences_finish(&st));
    assert(result.count == 3 && !strcmp(result.text, "你好测试！甲，乙。"));
    assert(!sentences_append(&st, "\xe4\xb8") && !sentences_append(&st, "\x80"));
    st.ctx = NULL;
    assert(!sentences_append(&st, "stop!") || !sentences_finish(&st));

    result = (result_t){0};
    st = (sentences_t){.speak = collect, .ctx = &result};
    char exact[SENTENCE_MAX + 1];
    memset(exact, 'x', SENTENCE_MAX);
    exact[SENTENCE_MAX] = 0;
    assert(sentences_append(&st, exact));
    assert(sentences_append(&st, "  末尾") && sentences_finish(&st));
    assert(result.count == 2 && !strncmp(result.text, exact, SENTENCE_MAX));
    assert(!strcmp(result.text + SENTENCE_MAX, "末尾"));

    /* Force split character boundaries in both 192-byte flash reads and
     * 180-byte sentence buffers. No input byte should be lost or duplicated. */
    char text[1200] = "";
    for (int i = 0; i < 100; ++i) strcat(text, mixed);
    result = (result_t){0};
    for (size_t off = 0; off < strlen(text);) {
        char chunk[193];
        size_t left = strlen(text) - off;
        size_t n = utf8_complete_prefix(text + off, left < 192 ? left : 192);
        assert(n);
        memcpy(chunk, text + off, n);
        chunk[n] = 0;
        assert(sentences_append(&st, chunk));
        off += n;
    }
    assert(sentences_finish(&st) && result.count > 6 && !strcmp(result.text, text));
}

int main(void)
{
    check_validation();
    check_reply_validation();
    for (enum audio_path path = PCM_CLIENT; path <= OPUS; ++path) {
        check_reply_retry(RETRY, path);
        check_reply_retry(STILL_SILENT, path);
        check_reply_retry(ALREADY_PLAYED, path);
        check_reply_retry(CANCELLED, path);
        check_reply_retry(MANUAL, path);
        check_reply_retry(NO_EXECUTOR, path);
    }
    check_sentences();
    check_markdown();
    puts("Core validation, reply playback, sentence and Markdown tests passed");
    return 0;
}

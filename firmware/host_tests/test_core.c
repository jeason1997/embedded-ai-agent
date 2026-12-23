/* Exercise validation and text segmentation only. Never execute an AI turn. */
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

static const char *unexpected_tts(const char *text, agent_pcm_fn play, void *ctx)
{
    (void)text; (void)play; (void)ctx;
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

static void check_sentences(void)
{
    const char *mixed = "aé中😀z";
    const size_t prefixes[] = {0, 1, 1, 3, 3, 3, 6, 6, 6, 6, 10, 11};
    for (size_t n = 0; n <= strlen(mixed); n++) {
        assert(utf8_complete_prefix(mixed, n) == prefixes[n]);
    }
    result_t result = {0};
    sentences_t st = {.speak = collect, .ctx = &result};
    assert(sentences_append(&st, "   **你好** \t(`世界`)\r\n\n（测试）！  甲，"));
    assert(result.count == 2);
    assert(sentences_append(&st, "乙。\n **\t"));
    assert(sentences_finish(&st) && sentences_finish(&st));
    assert(result.count == 3 && !strcmp(result.text, "你好 世界测试！甲，乙。"));
    assert(!sentences_append(&st, "\xe4\xb8") && !sentences_append(&st, "\x80"));
    st.ctx = NULL;
    assert(!sentences_append(&st, "stop!"));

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
    check_sentences();
    puts("Core validation and sentence tests passed");
    return 0;
}

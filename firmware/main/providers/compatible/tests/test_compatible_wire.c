/* Offline protocol tests only. No device/server emulation or network client. */
#include "compatible_wire.h"
#include "cJSON.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static bool count_bytes(const char *text, void *ctx)
{
    if (!ctx) return false;
    *(size_t *)ctx += strlen(text);
    return true;
}

static void check_stream(void)
{
    static const char input[] =
        ": keepalive\r\n\r\n"
        "data: {\"choices\":[{\"delta\":{\"role\":\"assistant\",\"reasoning_content\":\"ignored\"}}]}\r\n"
        "data: {\"choices\":[{\"delta\":{\"content\":\"你好\"}}]}\n\n"
        "data:{\"choices\":[{\"delta\":{\"content\":\"!\"},\"finish_reason\":\"stop\"}]}\n"
        "data: {\"choices\":[],\"usage\":{}}\r\n"
        "data: [DONE]";
    for (size_t width = 1; width <= sizeof(input); width++) {
        size_t emitted = 0;
        compatible_stream_t stream = {.emit = count_bytes, .ctx = &emitted};
        for (size_t i = 0; i < sizeof(input) - 1; i += width) {
            size_t left = sizeof(input) - 1 - i;
            compatible_feed(&stream, input + i, left < width ? left : width);
        }
        assert(compatible_complete(&stream));
        assert(emitted == strlen("你好!") && !strcmp(stream.turn.assistant, "你好!"));
    }
}

static void check_failures(void)
{
    const char *delta = "data: {\"choices\":[{\"delta\":{\"content\":\"A\"}}]}\n";
    const char *bad[] = {
        "", /* truncated */
        "data: nonsense\n",
        "event: error\n",
        "data: {\"choices\":[{}]}\n",
        "data: {\"error\":{\"code\":429}}\n",
        "data: {\"choices\":[{\"finish_reason\":\"length\"}]}\n",
        "data: {\"choices\":[{\"delta\":{\"content\":12}}]}\n",
    };
    size_t emitted = 0;
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        compatible_stream_t stream = {.emit = count_bytes, .ctx = &emitted};
        compatible_feed(&stream, delta, strlen(delta));
        compatible_feed(&stream, bad[i], strlen(bad[i]));
        if (*bad[i]) compatible_feed(&stream, "data: [DONE]\n", 13);
        assert(!compatible_complete(&stream));
    }
    compatible_stream_t rejected = {.emit = count_bytes};
    compatible_feed(&rejected, delta, strlen(delta));
    assert(rejected.failed);
    compatible_stream_t overflow = {.emit = count_bytes, .ctx = &emitted};
    for (size_t n = 0; n < sizeof(overflow.line); ++n) compatible_feed(&overflow, "a", 1);
    assert(overflow.failed);
}

static void check_requests(void)
{
    compatible_history_t history = {0};
    agent_prompt_t prompt = {.text = "A \"quote\"\n", .conversation_id = "one"};
    size_t emitted = 0;
    compatible_stream_t stream = {.emit = count_bytes, .ctx = &emitted};
    const char *delta = "data: {\"choices\":[{\"delta\":{\"content\":\"😀!\"}}]}\n";
    for (int n = 0; n < 340; n++) compatible_feed(&stream, delta, strlen(delta));
    compatible_feed(&stream, "data: [DONE]\n", 13);
    assert(compatible_complete(&stream) && emitted == 1700 && stream.saved == 1535);
    compatible_commit(&history, "one", "old", &stream);
    compatible_commit(&history, "one", "recent", &stream);
    compatible_commit(&history, "one", "last", &stream);
    assert(history.count == 2 && !strcmp(history.turns[0].user, "recent"));

    char *body = compatible_request(&prompt, &history, "deepseek-flash", false);
    assert(body && strstr(body, "\"stream\":true") && strstr(body, "\"type\":\"disabled\""));
    cJSON *root = cJSON_Parse(body);
    const cJSON *messages = cJSON_GetObjectItem(root, "messages");
    assert(cJSON_GetArraySize(messages) == 5);
    cJSON *user = cJSON_GetArrayItem(messages, 4);
    assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(user, "content")), prompt.text));
    cJSON_Delete(root);
    cJSON_free(body);

    prompt.conversation_id = "stale";
    prompt.image_url = "https://example.org/photo.jpg";
    assert(!compatible_request(&prompt, &history, "deepseek-flash", false));
    body = compatible_request(&prompt, &history, "qwen3-vl-plus", true);
    assert(body && strstr(body, "\"enable_thinking\":false") && strstr(body, prompt.image_url));
    assert(strstr(body, "\"image_url\":{") && !strstr(body, "recent") && !strstr(body, "last"));
    cJSON_free(body);
    prompt.image_url = "http://example.org/photo.jpg";
    assert(!compatible_request(&prompt, &history, "qwen3-vl-plus", true));
    compatible_commit(&history, "two", "fresh", &stream);
    assert(history.count == 1 && !strcmp(history.id, "two"));
}

int main(void)
{
    check_stream();
    check_failures();
    check_requests();
    puts("Chat Completions wire tests passed");
    return 0;
}

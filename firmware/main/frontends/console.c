#include "frontends.h"
#include "runtime.h"
#ifdef AGENT_LUA
#include "scripts.h"
#endif

#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

static char s_line[AGENT_TEXT_MAX + 1];

/* Return the byte length of the last UTF-8 codepoint in buf[0..n). */
static size_t utf8_last_len(const unsigned char *buf, size_t n) {
    size_t i = n - 1;
    while (i > 0 && (buf[i] & 0xC0) == 0x80) i--;
    return n - i;
}

/* Terminal cell width of one UTF-8 codepoint (0 = combining, 2 = wide/CJK). */
static int utf8_width(const unsigned char *p, size_t len) {
    uint32_t cp = 0;
    if (len == 1) cp = p[0];
    else if (len == 2) cp = ((uint32_t)(p[0] & 0x1F) << 6) | (p[1] & 0x3F);
    else if (len == 3) cp = ((uint32_t)(p[0] & 0x0F) << 12) | ((uint32_t)(p[1] & 0x3F) << 6) | (p[2] & 0x3F);
    else if (len == 4) cp = ((uint32_t)(p[0] & 0x07) << 18) | ((uint32_t)(p[1] & 0x3F) << 12) | ((uint32_t)(p[2] & 0x3F) << 6) | (p[3] & 0x3F);
    else return 1;
    if (cp == 0 || cp < 0x20 || (cp >= 0x7F && cp < 0xA0)) return 0;
    if ((cp >= 0x0300 && cp <= 0x036F) || (cp >= 0x1AB0 && cp <= 0x1AFF) ||
        (cp >= 0x1DC0 && cp <= 0x1DFF) || (cp >= 0x20D0 && cp <= 0x20FF) ||
        (cp >= 0xFE20 && cp <= 0xFE2F)) return 0;
    if ((cp >= 0x1100 && cp <= 0x115F) ||
        (cp >= 0x2E80 && cp <= 0xA4CF && cp != 0x303F) ||
        (cp >= 0xAC00 && cp <= 0xD7A3) ||
        (cp >= 0xF900 && cp <= 0xFAFF) ||
        (cp >= 0xFE10 && cp <= 0xFE19) ||
        (cp >= 0xFE30 && cp <= 0xFE6F) ||
        (cp >= 0xFF00 && cp <= 0xFF60) ||
        (cp >= 0xFFE0 && cp <= 0xFFE6) ||
        (cp >= 0x1F300 && cp <= 0x1FAFF) ||
        (cp >= 0x20000 && cp <= 0x3FFFD)) return 2;
    return 1;
}

static int read_line(char *buf, size_t cap) {
    /* fsync() after each write bypasses the USB Serial/JTAG line buffering so
     * the prompt and each typed byte are visible immediately. */
    static const char prompt[] = "你> ";
    write(STDOUT_FILENO, prompt, sizeof(prompt) - 1);
    fsync(STDOUT_FILENO);
    size_t n = 0;
    bool too_long = false;
    for (;;) {
        unsigned char uch = 0;
        ssize_t got = read(STDIN_FILENO, &uch, 1);
        if (got <= 0) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        int c = (int)uch;
        if (c == '\r' || c == '\n') {
            /* CR/LF leftovers after a line ending arrive as empty lines; do
             * not return early, otherwise the caller prints a second prompt. */
            if (too_long) {
                puts("\n输入过长，本轮未发送");
                return 0;
            }
            if (n == 0) continue;
            write(STDOUT_FILENO, "\n", 1);
            fsync(STDOUT_FILENO);
            break;
        }
        if (c == 3 || c == 4) { /* ignore Ctrl-C / Ctrl-D */
            continue;
        }
        if (c == 8 || c == 127) {
            if (n > 0) {
                size_t clen = utf8_last_len((const unsigned char *)buf, n);
                n -= clen;
                int w = utf8_width((const unsigned char *)buf + n, clen);
                /* one backspace erases one terminal cell; CJK chars are 2 cells */
                for (int i = 0; i < w; ++i) write(STDOUT_FILENO, "\b", 1);
                for (int i = 0; i < w; ++i) write(STDOUT_FILENO, " ", 1);
                for (int i = 0; i < w; ++i) write(STDOUT_FILENO, "\b", 1);
                fsync(STDOUT_FILENO);
            }
            continue;
        }
        if (c >= 32) {
            if (n + 1 < cap) {
                buf[n++] = (char)uch;
                write(STDOUT_FILENO, &uch, 1);
                fsync(STDOUT_FILENO);
            } else {
                too_long = true;
            }
        }
    }
    buf[n] = 0;
    return (int)n;
}


bool console_event(agent_event_t kind, const char *value, void *ctx)
{
    switch (kind) {
        case AGENT_LISTENING: printf("[已就绪，请说话]\n"); break;
        case AGENT_TRANSCRIPT: printf("你> %s\n", value); break;
        case AGENT_THINKING: printf("AI> "); break;
        case AGENT_DELTA: printf("%s", value); break;
        case AGENT_ASSISTANT: printf("\n"); break;
        case AGENT_ERROR: printf("\n[错误] %s\n", value); break;
        case AGENT_IDLE: if (ctx) xSemaphoreGive((SemaphoreHandle_t)ctx); break;
        default: break;
    }
    return true;
}

void console_run(void)
{
    SemaphoreHandle_t s_done = xSemaphoreCreateBinary();
    ESP_ERROR_CHECK(s_done ? ESP_OK : ESP_ERR_NO_MEM);
    const agent_frontend_t console = { .event = console_event, .ctx = s_done };
    printf("输入文字发送，/new 开新会话，/id 显示会话 ID。\n");
    if (i2s_available()) printf("/talk 开始板载语音对话，/stop 结束采集。\n");
    for (;;) {
        int n = read_line(s_line, sizeof(s_line));
        while (n > 0 && (s_line[n - 1] == ' ' || s_line[n - 1] == '\t')) s_line[--n] = 0;
        if (!n) continue;
#ifdef AGENT_LUA
        if (!strncmp(s_line, "/lua ", 5)) {
            char reply[256];
            script_command(s_line + 5, reply, sizeof(reply));
            printf("[lua] %s\n", reply);
            continue;
        }
#endif
        if (strcmp(s_line, "/new") == 0) {
            puts(runtime_reset() ? "已开始新会话" : "设备忙");
        } else if (strcmp(s_line, "/id") == 0) {
            char id[AGENT_ID_SIZE];
            runtime_id(id);
            puts(id[0] ? id : "(none)");
        } else if (strcmp(s_line, "/talk") == 0) {
            const char *error = i2s_start();
            if (error) puts(error);
        } else if (strcmp(s_line, "/stop") == 0) {
            i2s_stop();
        } else {
            agent_request_t request = { .action = AGENT_TEXT, .prompt.text = s_line };
            const char *error = runtime_submit(&request, &console);
            if (error) puts(error);
            else xSemaphoreTake(s_done, portMAX_DELAY);
        }
    }
}

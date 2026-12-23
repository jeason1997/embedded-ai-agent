#include "sentences.h"
#include <string.h>

size_t utf8_complete_prefix(const char *data, size_t len)
{
    if (!len) return 0;
    size_t i = len - 1;
    while (i && ((unsigned char)data[i] & 0xc0) == 0x80) --i;
    unsigned char c = data[i];
    size_t n = c < 0x80 ? 1 : c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
    return i + n > len ? i : len;
}

bool sentences_finish(sentences_t *st)
{
    while (st->len && st->text[st->len - 1] == ' ') --st->len;
    if (!st->len) return true;
    st->text[st->len] = 0;
    st->len = 0;
    return st->speak(st->text, st->ctx);
}

static bool utf8_punct(const char *s, size_t len, bool *strong)
{
    unsigned char c = (unsigned char)s[len - 1];
    *strong = true;
    if (c == '.' || c == '!' || c == '?' || c == ';') return true;
    if (len >= 3) {
        const unsigned char *p = (const unsigned char *)s + len - 3;
        if (p[0] == 0xE3 && p[1] == 0x80 && p[2] == 0x82) return true; /* 。 */
        if (p[0] == 0xEF && p[1] == 0xBC &&
            (p[2] == 0x81 || p[2] == 0x9F || p[2] == 0x9B)) return true; /* ！？； */
        if (p[0] == 0xEF && p[1] == 0xBC && (p[2] == 0x8C || p[2] == 0x9A)) {
            *strong = false;
            return true; /* ，： can start playback a little earlier */
        }
    }
    *strong = false;
    return c == ',' || c == ':';
}

bool sentences_append(sentences_t *st, const char *text)
{
    const unsigned char *p = (const unsigned char *)text;
    while (*p) {
        unsigned char c = *p;
        if ((c >= 0x80 && c < 0xc2) || c > 0xf4) return false;
        size_t n = c < 0x80 ? 1 : c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
        for (size_t i = 1; i < n; ++i) {
            if ((p[i] & 0xc0) != 0x80) return false;
        }
        if (c == '\n' || c == '\r') {
            if (!sentences_finish(st)) return false;
        } else if (c <= ' ') {
            if (st->len && st->text[st->len - 1] != ' ') {
                if (st->len == SENTENCE_MAX) {
                    if (!sentences_finish(st)) return false;
                } else {
                    st->text[st->len++] = ' ';
                }
            }
        } else if (!strchr("`*()", c) &&
                   !(n == 3 && p[0] == 0xef && p[1] == 0xbc && (p[2] == 0x88 || p[2] == 0x89))) {
            if (st->len + n > SENTENCE_MAX && !sentences_finish(st)) return false;
            memcpy(st->text + st->len, p, n);
            st->len += n;
            bool strong;
            if (utf8_punct(st->text, st->len, &strong) &&
                (strong || st->len >= SENTENCE_MAX / 2) && !sentences_finish(st)) return false;
        }
        p += n;
    }
    return true;
}

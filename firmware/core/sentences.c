#include "sentences.h"
#include <ctype.h>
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

static bool flush(sentences_t *st)
{
    while (st->len && st->text[st->len - 1] == ' ') --st->len;
    if (!st->content) {
        st->len = 0;
        return true;
    }
    st->content = false;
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

static bool emit(sentences_t *st, const unsigned char *p, size_t n)
{
    if (*p <= ' ') {
        if (!st->len || st->text[st->len - 1] == ' ') return true;
        if (st->len == SENTENCE_MAX) return flush(st);
        st->text[st->len++] = ' ';
        return true;
    }
    if (st->len + n > SENTENCE_MAX && !flush(st)) return false;
    memcpy(st->text + st->len, p, n);
    st->len += n;
    bool strong;
    bool punct = utf8_punct(st->text, st->len, &strong);
    if (!punct && !strchr("-+=~", *p)) st->content = true;
    if (punct && (strong || st->len >= SENTENCE_MAX / 2)) return flush(st);
    return true;
}

/* Delay only the characters that might be a list number, sign or URL scheme.
 * Ordinary words and negative numbers must survive an unsuccessful match. */
static bool release_prefix(sentences_t *st)
{
    if (st->used) st->line_started = true;
    for (unsigned i = 0; i < st->used; ++i) {
        if (!emit(st, (const unsigned char *)&st->prefix[i], 1)) return false;
    }
    st->used = 0;
    return true;
}

static bool possible_url(const char *prefix, unsigned n, bool *matched)
{
    static const char *const schemes[] = { "http://", "https://", "www." };
    for (unsigned i = 0; i < sizeof(schemes) / sizeof(*schemes); ++i) {
        const char *scheme = schemes[i];
        unsigned j = 0;
        while (j < n && scheme[j] && tolower((unsigned char)prefix[j]) == scheme[j]) ++j;
        if (j == n) {
            *matched = scheme[n] == 0;
            return true;
        }
    }
    return false;
}

static bool close_run(sentences_t *st)
{
    char mark = st->run;
    unsigned width = st->width;
    st->run = 0;
    st->width = 0;
    if (st->inline_ticks) {
        if (width == st->inline_ticks) st->inline_ticks = 0;
    } else if (!st->line_started && width >= 3) {
        st->fence = mark;
        st->fence_width = width;
    } else if (mark == '`') {
        st->inline_ticks = width;
    } else if (width == 1 && !emit(st, (const unsigned char *)"~", 1)) {
        return false;
    }
    st->line_started = true;
    return true;
}

static bool markdown(sentences_t *st, const unsigned char *p, size_t n)
{
    unsigned char c = *p;
    bool eol = c == '\n' || c == '\r';
    if (st->run) {
        if (c == st->run) {
            ++st->width;
            return true;
        }
        if (!close_run(st)) return false;
    }
    if (st->fence) {
        /* Only a matching delimiter on its own line may close a block. */
        if (eol) {
            if (!st->line_started && st->width >= st->fence_width) st->fence = 0;
            st->line_started = false;
            st->width = 0;
        } else if (!st->line_started && c == st->fence) {
            ++st->width;
        } else if (c > ' ' && !(c == '>' && !st->width)) {
            st->line_started = true;
        }
        return true;
    }
    if (st->bang) {
        st->bang = false;
        if (c == '[') {
            st->image_depth = 1;
            return true;
        }
        if (!emit(st, (const unsigned char *)"!", 1)) return false;
    }
    if (st->used) {
        char last = st->prefix[st->used - 1];
        if (isdigit((unsigned char)st->prefix[0])) {
            if (isdigit((unsigned char)last) && ((isdigit(c) && st->used < 9) ||
                                                   c == '.' || c == ')')) {
                st->prefix[st->used++] = c;
                return true;
            }
            if ((last == '.' || last == ')') && c <= ' ') st->used = 0;
        } else if (last == '-' || last == '+') {
            if (c <= ' ') st->used = 0;
        } else {
            st->prefix[st->used] = c;
            bool matched;
            if (possible_url(st->prefix, st->used + 1, &matched)) {
                if (matched) {
                    st->in_url = st->line_started = true;
                    st->used = 0;
                } else ++st->used;
                return true;
            }
        }
        if (!release_prefix(st)) return false;
    }
    if (eol) {
        st->line_started = st->after_label = st->in_url = false;
        st->image_depth = st->destination_depth = 0;
        st->inline_ticks = 0;
        return flush(st);
    }
    if (st->image_depth) {
        if (c == '[') ++st->image_depth;
        if (c == ']' && !--st->image_depth) st->after_label = true;
        return true;
    }
    if (st->after_label) {
        st->after_label = false;
        if (c == '(') {
            st->destination_depth = 1;
            return true;
        }
    }
    if (st->destination_depth) {
        if (c == '(') ++st->destination_depth;
        if (c == ')') --st->destination_depth;
        return true;
    }
    if (st->in_url) {
        if (n == 1 && c > ' ' && !strchr("<>)]", c)) return true;
        st->in_url = false;
    }
    if (c == '`' || (!st->inline_ticks && c == '~')) {
        st->run = c;
        st->width = 1;
        return true;
    }
    if (st->inline_ticks) return true;
    if (!st->line_started && (c <= ' ' || c == '#' || c == '>')) return true;
    if ((!st->line_started && (isdigit(c) || c == '-' || c == '+')) ||
        c == 'h' || c == 'H' || c == 'w' || c == 'W') {
        st->prefix[0] = c;
        st->used = 1;
        return true;
    }
    if (c == '!') {
        st->bang = true;
        return true;
    }
    if (c == ']') st->after_label = true;
    if (strchr("*_[]()<>", c) ||
        (n == 3 && p[0] == 0xef && p[1] == 0xbc && (p[2] == 0x88 || p[2] == 0x89)))
        return true;
    if (c == '|') return emit(st, (const unsigned char *)" ", 1);
    st->line_started = true;
    return emit(st, p, n);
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
        if (!markdown(st, p, n)) return false;
        p += n;
    }
    return true;
}

bool sentences_finish(sentences_t *st)
{
    return markdown(st, (const unsigned char *)"\n", 1);
}

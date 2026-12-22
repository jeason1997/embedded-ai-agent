/* Pure C implementation of the Doubao /samantha a_bogus signer.
 * Ported from the validated Python implementation (doubao_signer.py /
 * direct/esp32/doubao_sign.py).  No dynamic allocation is used.
 */
#include "a_bogus.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "esp_random.h"
#endif

static const char *S3_ALPHABET = "ckdp1h4ZKsUB80/Mfvw36XIgR25+WQAlEi7NLboqYTOPuzmFjJnryx9HVGDaStCe";
static const char *S4_ALPHABET = "Dkdpgh2ZmsQB80/MfvV36XI1R45-WUAlEixNLwoqYTOPuzKFjJnry79HbGcaStCe=";
static const char *B64_ALPHABET = "Dkdpgh4ZKsQB80/Mfvw36XI1R25-WUAlEi7NLboqYTOPuzmFjJnryx9HVGcaStCe=";

static const uint16_t *g_test_rand = NULL;
static int g_test_rand_count = 0;
static int g_test_rand_idx = 0;

void abogus_set_test_rand(const uint16_t *values, int count) {
    g_test_rand = values;
    g_test_rand_count = count;
    g_test_rand_idx = 0;
}

static uint32_t ab_randbelow(uint32_t n) {
    if (n <= 1) return 0;
    if (g_test_rand && g_test_rand_count > 0) {
        uint32_t v = g_test_rand[g_test_rand_idx % g_test_rand_count];
        g_test_rand_idx++;
        return v % n;
    }
#ifdef ESP_PLATFORM
    return esp_random() % n;
#else
    return (uint32_t)rand() % n;
#endif
}

static const char *b64_alphabet(int which) {
    if (which == 3) return S3_ALPHABET;
    if (which == 4) return S4_ALPHABET;
    return B64_ALPHABET;
}

/* ------------------------------ SM3 ------------------------------ */
static uint32_t rotl32(uint32_t x, unsigned n) {
    n &= 31u;
    return n ? (x << n) | (x >> (32u - n)) : x;
}
static uint32_t sm3_p0(uint32_t x) { return x ^ rotl32(x, 9) ^ rotl32(x, 17); }
static uint32_t sm3_p1(uint32_t x) { return x ^ rotl32(x, 15) ^ rotl32(x, 23); }

typedef struct {
    uint32_t v[8];
    uint8_t buf[64];
    size_t buflen;
    uint64_t total;
} sm3_ctx;

static void sm3_compress(uint32_t v[8], const uint8_t block[64]) {
    uint32_t w[68], w1[64];
    for (int i = 0; i < 16; ++i) {
        w[i] = ((uint32_t)block[4 * i] << 24) | ((uint32_t)block[4 * i + 1] << 16) |
               ((uint32_t)block[4 * i + 2] << 8) | (uint32_t)block[4 * i + 3];
    }
    for (int j = 16; j < 68; ++j) {
        w[j] = sm3_p1(w[j - 16] ^ w[j - 9] ^ rotl32(w[j - 3], 15)) ^ rotl32(w[j - 13], 7) ^ w[j - 6];
    }
    for (int j = 0; j < 64; ++j) w1[j] = w[j] ^ w[j + 4];
    uint32_t a = v[0], b = v[1], c = v[2], d = v[3];
    uint32_t e = v[4], f = v[5], g = v[6], h = v[7];
    for (int j = 0; j < 64; ++j) {
        uint32_t tj = (j <= 15) ? 0x79CC4519u : 0x7A879D8Au;
        uint32_t ss1 = rotl32(rotl32(a, 12) + e + rotl32(tj, (unsigned)j), 7);
        uint32_t ss2 = ss1 ^ rotl32(a, 12);
        uint32_t ff = (j <= 15) ? (a ^ b ^ c) : ((a & b) | (a & c) | (b & c));
        uint32_t gg = (j <= 15) ? (e ^ f ^ g) : ((e & f) | ((~e) & g));
        uint32_t tt1 = ff + d + ss2 + w1[j];
        uint32_t tt2 = gg + h + ss1 + w[j];
        d = c; c = rotl32(b, 9); b = a; a = tt1;
        h = g; g = rotl32(f, 19); f = e; e = sm3_p0(tt2);
    }
    v[0] ^= a; v[1] ^= b; v[2] ^= c; v[3] ^= d;
    v[4] ^= e; v[5] ^= f; v[6] ^= g; v[7] ^= h;
}

static void sm3_init(sm3_ctx *c) {
    c->v[0] = 0x7380166Fu; c->v[1] = 0x4914B2B9u; c->v[2] = 0x172442D7u; c->v[3] = 0xDA8A0600u;
    c->v[4] = 0xA96F30BCu; c->v[5] = 0x163138AAu; c->v[6] = 0xE38DEE4Du; c->v[7] = 0xB0FB0E4Eu;
    c->buflen = 0;
    c->total = 0;
}

static void sm3_update(sm3_ctx *c, const uint8_t *data, size_t len) {
    c->total += len;
    while (len) {
        size_t take = 64 - c->buflen;
        if (take > len) take = len;
        memcpy(c->buf + c->buflen, data, take);
        c->buflen += take;
        data += take;
        len -= take;
        if (c->buflen == 64) {
            sm3_compress(c->v, c->buf);
            c->buflen = 0;
        }
    }
}

static void sm3_final(sm3_ctx *c, uint8_t out[32]) {
    uint64_t bits = c->total * 8u;
    uint8_t pad[64];
    size_t padlen = (c->buflen < 56) ? (56 - c->buflen) : (120 - c->buflen);
    memset(pad, 0, sizeof(pad));
    pad[0] = 0x80;
    sm3_update(c, pad, padlen);
    uint8_t lenbuf[8];
    for (int i = 0; i < 8; ++i) lenbuf[i] = (uint8_t)(bits >> (56 - 8 * i));
    sm3_update(c, lenbuf, 8);
    for (int i = 0; i < 8; ++i) {
        out[4 * i] = (uint8_t)(c->v[i] >> 24);
        out[4 * i + 1] = (uint8_t)(c->v[i] >> 16);
        out[4 * i + 2] = (uint8_t)(c->v[i] >> 8);
        out[4 * i + 3] = (uint8_t)c->v[i];
    }
}

static void sm3_parts(const uint8_t *a, size_t alen, const uint8_t *b, size_t blen, uint8_t out[32]) {
    sm3_ctx c;
    sm3_init(&c);
    if (a && alen) sm3_update(&c, a, alen);
    if (b && blen) sm3_update(&c, b, blen);
    sm3_final(&c, out);
}

static void sm3_twice_parts(const uint8_t *a, size_t alen, const uint8_t *b, size_t blen, uint8_t out[32]) {
    uint8_t h1[32];
    sm3_parts(a, alen, b, blen, h1);
    sm3_parts(h1, 32, NULL, 0, out);
}

/* ------------------------------ RC4 / base64 ------------------------------ */
static void rc4_long(const uint8_t *key, size_t klen, const uint8_t *data, size_t dlen, uint8_t *out) {
    uint8_t s[256];
    for (int i = 0; i < 256; ++i) s[i] = (uint8_t)(255 - i);
    unsigned j = 0;
    for (unsigned i = 0; i < 256; ++i) {
        j = (j + (unsigned)s[i] * j + key[i % klen]) & 255u;
        uint8_t t = s[i]; s[i] = s[(int)j]; s[(int)j] = t;
    }
    unsigned a = 0;
    j = 0;
    for (size_t i = 0; i < dlen; ++i) {
        a = (a + 1) & 255u;
        j = (j + s[a]) & 255u;
        uint8_t t = s[a]; s[a] = s[j]; s[j] = t;
        out[i] = data[i] ^ s[(s[a] + s[j]) & 255u];
    }
}

static size_t custom_base64(const uint8_t *data, size_t len, const char *alphabet, char *out) {
    size_t o = 0, i = 0;
    while (len >= i + 3) {
        uint32_t n = ((uint32_t)data[i] << 16) | ((uint32_t)data[i + 1] << 8) | data[i + 2];
        i += 3;
        out[o++] = alphabet[(0xFC0000u & n) >> 18];
        out[o++] = alphabet[(0x3F000u & n) >> 12];
        out[o++] = alphabet[(0xFC0u & n) >> 6];
        out[o++] = alphabet[0x3Fu & n];
    }
    if (len - i > 0) {
        uint32_t n = ((uint32_t)data[i] << 16) | ((len > i + 1) ? ((uint32_t)data[i + 1] << 8) : 0);
        out[o++] = alphabet[(0xFC0000u & n) >> 18];
        out[o++] = alphabet[(0x3F000u & n) >> 12];
        out[o++] = (len > i + 1) ? alphabet[(0xFC0u & n) >> 6] : '=';
        out[o++] = '=';
    }
    out[o] = 0;
    return o;
}

static void env_base64(const char *ua, char *out) {
    static const uint8_t key[3] = {0, 129, 14}; /* chr(0)+chr(129)+chr(14), ASCII range */
    size_t n = strlen(ua);
    uint8_t enc[256];
    rc4_long(key, sizeof(key), (const uint8_t *)ua, n, enc);
    custom_base64(enc, n, S3_ALPHABET, out);
}

static void ob4(const uint8_t *pair, int plen, int mode, uint8_t out[4]) {
    uint8_t lo = (uint8_t)(ab_randbelow(65535) & 255);
    uint8_t hi = (uint8_t)((ab_randbelow(65535) >> 8) & 255);
    if (mode == 1) hi = (uint8_t)ab_randbelow(40);
    uint8_t x0 = plen > 0 ? pair[0] : 0;
    uint8_t x1 = plen > 1 ? pair[1] : 0;
    out[0] = (uint8_t)((lo & 170) | (x0 & 85));
    out[1] = (uint8_t)((lo & 85) | (x0 & 170));
    out[2] = (uint8_t)((hi & 170) | (x1 & 85));
    out[3] = (uint8_t)((hi & 85) | (x1 & 170));
}

static size_t ob_chunk3(const uint8_t *a, size_t n, uint8_t *out) {
    size_t i = 0, o = 0;
    while (i < n) {
        if (i + 2 < n) {
            uint8_t r = (uint8_t)(ab_randbelow(1000) & 255);
            uint8_t x0 = a[i], x1 = a[i + 1], x2 = a[i + 2];
            out[o++] = (uint8_t)((r & 145) | (x0 & 110));
            out[o++] = (uint8_t)((r & 66) | (x1 & 189));
            out[o++] = (uint8_t)((r & 44) | (x2 & 211));
            out[o++] = (uint8_t)((x0 & 145) | (x1 & 66) | (x2 & 44));
            i += 3;
        } else {
            out[o++] = a[i];
            i++;
            if (i < n && a[i]) out[o++] = a[i];
            i++;
        }
    }
    return o;
}

static int long_a_bogus(const char *query, const char *body, const char *ua, uint64_t now_ms,
                        char out[256]) {
    const char salt[] = "dhzx";
    uint8_t qh[32], bh[32], eh[32];
    sm3_twice_parts((const uint8_t *)query, strlen(query), (const uint8_t *)salt, 4, qh);
    sm3_twice_parts((const uint8_t *)body, strlen(body), (const uint8_t *)salt, 4, bh);

    char env_str[256];
    env_base64(ua, env_str);
    sm3_parts((const uint8_t *)env_str, strlen(env_str), NULL, 0, eh);

    int64_t day = (int64_t)(((int64_t)now_ms - 1721836800000LL) / 1000LL / 60LL / 60LL / 24LL / 14LL);
    uint64_t t = now_ms, ink = now_ms - 1;
    int time_bytes[6], ink_bytes[6], page_bytes[4], aid_bytes[4];
    for (int i = 0; i < 6; ++i) { time_bytes[i] = (int)((t >> (8 * i)) & 255); ink_bytes[i] = (int)((ink >> (8 * i)) & 255); }
    for (int i = 0; i < 4; ++i) { page_bytes[i] = (int)(((uint64_t)26930u >> (8 * i)) & 255); aid_bytes[i] = (int)(((uint64_t)497858u >> (8 * i)) & 255); }
    int env_code_bytes[2] = {129 & 255, (129 >> 8) & 255};
    int env_bytes[6] = {79 & 255, (79 >> 8) & 255, 0, 0, 0, 0};
    int ub_bytes[4] = {14 & 255, (14 >> 8) & 255, (14 >> 16) & 255, (14 >> 24) & 255};
    int h51 = qh[3];
    while (h51 == 11) h51 = 12;
    if (79 & 2) h51 = 11;
    int h55 = bh[4];
    while (h55 == 8) h55 = 9;
    if (79 & 4) h55 = 8;
    int h59 = eh[5];
    while (h59 == 12) h59 = 13;
    if (79 & 8) h59 = 12;

    const char *screen = "0|0|0|0|1440|900|1440|900|MacIntel";
    size_t screen_len = strlen(screen);
    char comma[8];
    snprintf(comma, sizeof(comma), "%d,", (int)((now_ms + 3) & 255));
    size_t comma_len = strlen(comma);
    static const uint8_t vbytes[8] = {1, 0, 0, 0, 129, 4, 170, 84};

    int xorv = 0;
    for (int i = 0; i < 8; ++i) xorv ^= vbytes[i];
#define XO(v) do { xorv ^= ((int)(v) & 255); } while (0)
    XO(41); XO(day); XO(6); XO(3);
    for (int i = 0; i < 6; ++i) XO(time_bytes[i]);
    XO(env_code_bytes[0]); XO(env_code_bytes[1]); XO(3);
    for (int i = 0; i < 6; ++i) XO(env_bytes[i]);
    for (int i = 0; i < 4; ++i) XO(ub_bytes[i]);
    XO(qh[9]); XO(qh[18]); XO(h51); XO(bh[10]); XO(bh[19]); XO(h55); XO(eh[11]); XO(eh[21]); XO(h59);
    for (int i = 0; i < 6; ++i) XO(ink_bytes[i]);
    for (int i = 0; i < 4; ++i) XO(page_bytes[i]);
    for (int i = 0; i < 4; ++i) XO(aid_bytes[i]);
    XO(screen_len & 255); XO((screen_len >> 8) & 255); XO(comma_len & 255); XO((comma_len >> 8) & 255);
#undef XO

    int base50[50] = {
        time_bytes[5], ub_bytes[0], eh[11], ink_bytes[1], aid_bytes[2], time_bytes[0], page_bytes[3], ub_bytes[1],
        env_code_bytes[0], qh[18], env_bytes[0], 3, h51, page_bytes[1], 3, qh[9],
        ink_bytes[4], ub_bytes[3], time_bytes[1], aid_bytes[0], (int)day, h55, time_bytes[2], page_bytes[2],
        h59, env_bytes[2], ink_bytes[2], ink_bytes[3], 6, aid_bytes[1], env_bytes[3], aid_bytes[3],
        eh[21], bh[10], env_bytes[4], env_bytes[1], time_bytes[4], page_bytes[0], bh[19], env_bytes[5],
        ink_bytes[5], ub_bytes[2], env_code_bytes[1], 41, ink_bytes[0], time_bytes[3],
        (int)(screen_len & 255), (int)((screen_len >> 8) & 255), (int)(comma_len & 255), (int)((comma_len >> 8) & 255)
    };
    uint8_t packet[160];
    size_t pn = 0;
    for (int i = 0; i < 50; ++i) packet[pn++] = (uint8_t)(base50[i] & 255);
    memcpy(packet + pn, screen, screen_len); pn += screen_len;
    memcpy(packet + pn, comma, comma_len); pn += comma_len;
    packet[pn++] = (uint8_t)(xorv & 255);

    uint8_t prefix[4], mid[320], inbuf[400], enc[400];
    static const uint8_t pair[2] = {3, 82};
    ob4(pair, 2, 1, prefix);
    size_t midlen = ob_chunk3(packet, pn, mid);
    memcpy(inbuf, vbytes, 8);
    memcpy(inbuf + 8, mid, midlen);
    rc4_long((const uint8_t *)"\xd3", 1, inbuf, 8 + midlen, enc);
    uint8_t b64_in[16 + 400];
    memcpy(b64_in, prefix, 4);
    memcpy(b64_in + 4, enc, 8 + midlen);
    return (int)custom_base64(b64_in, 4 + 8 + midlen, S4_ALPHABET, out);
}

/* ------------------------------ query builder ------------------------------ */
static int q_plus(char *out, size_t outsz, const char *s) {
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
        unsigned c = *p;
        int safe = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                   c == '_' || c == '.' || c == '-' || c == '~';
        if (safe) {
            if (o + 1 >= outsz) return -1;
            out[o++] = (char)c;
        } else if (c == ' ') {
            if (o + 1 >= outsz) return -1;
            out[o++] = '+';
        } else {
            if (o + 3 >= outsz) return -1;
            out[o++] = '%'; out[o++] = hex[c >> 4]; out[o++] = hex[c & 15];
        }
    }
    if (o >= outsz) return -1;
    out[o] = 0;
    return (int)o;
}

static int append_kv(char *out, size_t outsz, size_t *pos, const char *k, const char *v) {
    if (*pos + 1 >= outsz) return -1;
    int n = q_plus(out + *pos, outsz - *pos, k);
    if (n < 0) return -1;
    *pos += (size_t)n;
    if (*pos + 1 >= outsz) return -1;
    out[(*pos)++] = '=';
    n = q_plus(out + *pos, outsz - *pos, v);
    if (n < 0) return -1;
    *pos += (size_t)n;
    return 0;
}

int doubao_build_path(const doubao_params_t *p, const char *body_json, uint64_t now_ms,
                      char *out, size_t out_size) {
    char query[1024];
    size_t qlen = 0;
    if (append_kv(query, sizeof(query), &qlen, "aid", "497858") < 0) return -1;
#define KV(k, v) do { if (qlen + 1 >= sizeof(query)) return -1; query[qlen++] = '&'; if (append_kv(query, sizeof(query), &qlen, k, v) < 0) return -1; } while (0)
    KV("device_id", p->device_id ? p->device_id : "");
    KV("device_platform", "web");
    KV("language", "zh");
    KV("pc_version", "3.17.3");
    KV("pkg_type", "release_version");
    KV("real_aid", "497858");
    KV("region", "CN");
    KV("samantha_web", "1");
    KV("sys_region", "CN");
    KV("tea_uuid", p->tea_uuid ? p->tea_uuid : "");
    KV("use-olympus-account", "1");
    KV("version_code", "20800");
    KV("web_id", p->web_id ? p->web_id : "");
    KV("web_tab_id", p->web_tab_id ? p->web_tab_id : "");
    KV("msToken", p->ms_token ? p->ms_token : "");
#undef KV
    query[qlen] = 0;
    char ab[256];
    long_a_bogus(query, body_json, p->user_agent, now_ms, ab);
    int n = snprintf(out, out_size, "/samantha/chat/completion?%s&a_bogus=", query);
    if (n < 0 || (size_t)n >= out_size) return -1;
    size_t pos = (size_t)n;
    int qn = q_plus(out + pos, out_size - pos, ab);
    if (qn < 0) return -1;
    return (int)(pos + (size_t)qn);
}

#ifdef ABOGUS_HOST_TEST
int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: %s now_ms < query_line+body\n", argv[0]); return 2; }
    static char query[2048], body[8192];
    if (!fgets(query, sizeof(query), stdin)) return 2;
    size_t ql = strlen(query);
    while (ql && (query[ql - 1] == '\n' || query[ql - 1] == '\r')) query[--ql] = 0;
    size_t bl = fread(body, 1, sizeof(body) - 1, stdin);
    body[bl] = 0;
    uint16_t seq[4096];
    for (int i = 0; i < 4096; ++i) seq[i] = (uint16_t)((i * 37 + 11) % 65000);
    abogus_set_test_rand(seq, 4096);
    char out[256];
    uint64_t now = strtoull(argv[1], NULL, 10);
    long_a_bogus(query, body, "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/135.0.0.0 Safari/537.36", now, out);
    puts(out);
    return 0;
}
#endif

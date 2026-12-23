#include "ogg_opus_decoder.h"
#include "agent.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <opus.h>

static FILE *g_out;
static size_t g_total;
static size_t g_calls;

static int on_pcm(const int16_t *pcm, size_t samples, void *ctx)
{
    (void)ctx;
    g_calls++;
    g_total += samples;
    if (!g_out) return 0;
    return fwrite(pcm, sizeof(int16_t), samples, g_out) == samples ? 0 : -1;
}

static int run_selftest(int out_rate)
{
    enum { FRAMES = 10, FRAME_48K = 960 };
    int err = 0;
    OpusEncoder *enc = opus_encoder_create(48000, 1, OPUS_APPLICATION_VOIP, &err);
    if (!enc || err != OPUS_OK) {
        fprintf(stderr, "opus encoder init failed: %d\n", err);
        return 1;
    }
    opus_int32 lookahead = 0;
    opus_encoder_ctl(enc, OPUS_GET_LOOKAHEAD(&lookahead));

    uint8_t stream[8192];
    size_t used = 0;
    uint32_t serial = 0x12345678u;
    uint32_t seq = 0;

    uint8_t head[19] = {'O', 'p', 'u', 's', 'H', 'e', 'a', 'd', 1, 1, 0, 0, 0x80, 0xbb, 0, 0, 0, 0, 0};
    head[10] = (uint8_t)(lookahead & 0xff);
    head[11] = (uint8_t)((lookahead >> 8) & 0xff);
    uint8_t tags[16] = {'O', 'p', 'u', 's', 'T', 'a', 'g', 's', 0, 0, 0, 0, 0, 0, 0, 0};

    uint8_t packets[FRAMES][256];
    int packet_len[FRAMES];
    const int16_t pcm48[FRAME_48K] = {0};
    for (int f = 0; f < FRAMES; f++) {
        packet_len[f] = opus_encode(enc, pcm48, FRAME_48K, packets[f], sizeof(packets[f]));
        if (packet_len[f] <= 0 || packet_len[f] > 255) {
            fprintf(stderr, "opus encode failed: %d\n", packet_len[f]);
            opus_encoder_destroy(enc);
            return 1;
        }
    }
    opus_encoder_destroy(enc);

    const uint8_t *page_packets[FRAMES + 2];
    int page_lens[FRAMES + 2];
    page_packets[0] = head;
    page_lens[0] = sizeof(head);
    page_packets[1] = tags;
    page_lens[1] = sizeof(tags);
    for (int f = 0; f < FRAMES; f++) {
        page_packets[f + 2] = packets[f];
        page_lens[f + 2] = packet_len[f];
    }
    for (int p = 0; p < FRAMES + 2; p++) {
        size_t len = 28u + (size_t)page_lens[p];
        if (used + len > sizeof(stream)) {
            fprintf(stderr, "selftest stream overflow\n");
            return 1;
        }
        uint8_t *og = stream + used;
        memcpy(og, "OggS", 4);
        og[4] = 0;
        og[5] = (uint8_t)((p == 0 ? 0x02 : 0) | (p == FRAMES + 1 ? 0x04 : 0));
        memset(og + 6, 0, 8);
        uint64_t granule = p < 2 ? 0 : (uint64_t)(p - 1) * FRAME_48K;
        for (int b = 0; b < 8; b++) {
            og[6 + b] = (uint8_t)(granule >> (8 * b));
        }
        for (int b = 0; b < 4; b++) {
            og[14 + b] = (uint8_t)(serial >> (8 * b));
            og[18 + b] = (uint8_t)(seq >> (8 * b));
        }
        ++seq;
        memset(og + 22, 0, 4); /* checksum: parser does not need it for self-test */
        og[26] = 1;
        og[27] = (uint8_t)page_lens[p];
        memcpy(og + 28, page_packets[p], (size_t)page_lens[p]);
        used += len;
    }

    ogg_opus_decoder_t dec;
    int ret = ogg_opus_decoder_init(&dec, out_rate, 1);
    if (ret != OGG_OPUS_OK) {
        fprintf(stderr, "decoder init failed: %d\n", ret);
        return 1;
    }
    g_total = 0;
    int ok = !ogg_opus_decoder_complete(&dec);
    /* Consecutive tracks can reuse a serial or introduce a new one.
     * Split the last page to exercise the TTSEnded completeness check. */
    enum { TRACKS = 3 };
    for (int track = 0; track < TRACKS; ++track) {
        if (track == 2) {
            for (size_t pos = 0; pos < used; pos += 28u + stream[pos + 27]) {
                stream[pos + 14] ^= 1;
            }
        }
        size_t step = track == 0 ? 37 : track == 1 ? 1 : used;
        for (size_t pos = 0; pos < used - 1; pos += step) {
            size_t n = used - 1 - pos < step ? used - 1 - pos : step;
            ret = ogg_opus_decoder_feed(&dec, stream + pos, n, on_pcm, NULL);
            if (ret != OGG_OPUS_OK) {
                fprintf(stderr, "selftest feed failed: %d opus=%d\n", ret, dec.last_error);
                ogg_opus_decoder_free(&dec);
                return 1;
            }
        }
        ok &= !ogg_opus_decoder_complete(&dec);
        ret = ogg_opus_decoder_feed(&dec, stream + used - 1, 1, on_pcm, NULL);
        ok &= ret == OGG_OPUS_OK && ogg_opus_decoder_complete(&dec);
    }
    size_t skipped = (size_t)(((uint64_t)lookahead * out_rate) / 48000u);
    size_t expected = TRACKS * ((size_t)FRAMES * (FRAME_48K * out_rate / 48000u) - skipped);
    ok &= dec.pages_seen == TRACKS * (FRAMES + 2) && dec.packets_decoded == TRACKS * FRAMES &&
          g_total == expected && dec.samples_output == expected;
    /* An unexpected serial change outside a BOS page is not a valid chain. */
    stream[5] = 0;
    stream[14] ^= 1;
    ok &= ogg_opus_decoder_feed(&dec, stream, 47, on_pcm, NULL) == OGG_OPUS_ERR_OGG;
    printf("selftest: %d Hz pages=%u packets=%u samples=%zu (expected %zu, pre_skip_48k=%d) %s\n",
           out_rate, dec.pages_seen, dec.packets_decoded, g_total, expected, (int)lookahead, ok ? "PASS" : "FAIL");
    ogg_opus_decoder_free(&dec);
    return ok ? 0 : 1;
}

int main(int argc, char **argv)
{
    if (argc == 1) {
        return run_selftest(12000) || run_selftest(16000) || run_selftest(24000);
    }
    if (argc != 3) {
        fprintf(stderr, "usage: %s [input.ogg output.pcm]  (no args runs synthetic self-test)\n", argv[0]);
        return 2;
    }
    FILE *in = fopen(argv[1], "rb");
    g_out = fopen(argv[2], "wb");
    if (!in || !g_out) {
        perror("open");
        return 2;
    }

    ogg_opus_decoder_t dec;
    int ret = ogg_opus_decoder_init(&dec, 24000, 1);
    if (ret != OGG_OPUS_OK) {
        fprintf(stderr, "init failed: %d\n", ret);
        return 1;
    }

    unsigned char buf[257]; /* deliberately not page/frame aligned */
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
        ret = ogg_opus_decoder_feed(&dec, buf, n, on_pcm, NULL);
        if (ret != OGG_OPUS_OK) {
            fprintf(stderr, "feed failed: %d opus=%d\n", ret, dec.last_error);
            ogg_opus_decoder_free(&dec);
            fclose(in);
            fclose(g_out);
            return 1;
        }
    }
    printf("pages=%u packets=%u samples=%u callbacks=%zu output_samples=%zu\n",
           dec.pages_seen, dec.packets_decoded, dec.samples_output, g_calls, g_total);
    ogg_opus_decoder_free(&dec);
    fclose(in);
    fclose(g_out);
    return 0;
}

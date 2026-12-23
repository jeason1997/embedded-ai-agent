#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef int (*ogg_opus_pcm_cb_t)(const int16_t *pcm, size_t samples, void *ctx);

/*
 * Streaming Ogg Opus decoder for the TTS Response.data byte stream.
 * One instance is independent of ESP-IDF so it can also be exercised on the
 * host against real captures.
 */
typedef struct {
    void *decoder;              /* OpusDecoder *, allocated by init */
    int sample_rate;            /* requested PCM output rate */
    int channels;               /* only 1 is used by Doubao TTS */
    uint8_t *ogg_buf;           /* streaming page assembly buffer */
    size_t ogg_cap;
    size_t ogg_len;
    uint8_t *packet_buf;        /* current packet assembly buffer */
    size_t packet_cap;
    size_t packet_len;
    uint32_t serial;
    int have_serial;
    int16_t *pcm;               /* decode scratch buffer */
    size_t pcm_capacity;        /* samples per channel */
    int packet_index;
    uint32_t pre_skip;
    uint32_t skip_remaining;
    uint32_t pages_seen;
    uint32_t packets_decoded;
    uint32_t samples_output;
    int last_error;
} ogg_opus_decoder_t;

#define OGG_OPUS_OK 0
#define OGG_OPUS_ERR_ARG -1
#define OGG_OPUS_ERR_NOMEM -2
#define OGG_OPUS_ERR_INIT -3
#define OGG_OPUS_ERR_OGG -4
#define OGG_OPUS_ERR_HEADER -5
#define OGG_OPUS_ERR_DECODE -6
#define OGG_OPUS_ERR_CALLBACK -7

int ogg_opus_decoder_init(ogg_opus_decoder_t *dec, int sample_rate, int channels);

/*
 * Feed one or more bytes of the Ogg byte stream. Decoded PCM is delivered
 * synchronously through `cb`; a non-zero return from `cb` is propagated as an
 * error. Returns OGG_OPUS_OK or one of the negative error codes.
 */
int ogg_opus_decoder_feed(ogg_opus_decoder_t *dec, const uint8_t *data, size_t len,
                          ogg_opus_pcm_cb_t cb, void *ctx);

/* Check at TTSEnded, even when the transport delivers a partial final page. */
bool ogg_opus_decoder_complete(const ogg_opus_decoder_t *dec);

void ogg_opus_decoder_free(ogg_opus_decoder_t *dec);

#ifdef __cplusplus
}
#endif

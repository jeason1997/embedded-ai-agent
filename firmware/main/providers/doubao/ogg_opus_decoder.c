#include "ogg_opus_decoder.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include <opus.h>

#define OPUS_MAX_FRAME_SAMPLES_48K 5760 /* 120 ms at 48 kHz */
#define OGG_PAGE_HEADER_SIZE 27
#define OGG_MAX_PAGE_SIZE (27 + 255 + 255 * 255)

/*
 * libogg's ogg_stream_state eagerly allocates a 16 KiB body arena, a lacing
 * array and a granule array. That is convenient for generic muxing, but on a
 * 400 KiB ESP32-C3 it is most of the heap left beside mbedTLS. Doubao TTS
 * emits one Opus packet per small Ogg page, so this module keeps only the
 * bytes of the page currently being received plus the current packet.
 * The page/lacing parser below follows RFC 3533 and feeds libopus directly.
 */

static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t read_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static int reserve(uint8_t **buf, size_t *cap, size_t need, size_t limit)
{
    if (need <= *cap) {
        return OGG_OPUS_OK;
    }
    if (need > limit) {
        return OGG_OPUS_ERR_OGG;
    }
    size_t next = *cap ? *cap : 1024;
    while (next < need) {
        next *= 2;
    }
    if (next > limit) {
        next = limit;
    }
    uint8_t *grown = realloc(*buf, next);
    if (!grown) {
        return OGG_OPUS_ERR_NOMEM;
    }
    *buf = grown;
    *cap = next;
    return OGG_OPUS_OK;
}

int ogg_opus_decoder_init(ogg_opus_decoder_t *dec, int sample_rate, int channels)
{
    if (!dec || sample_rate <= 0 || (channels != 1 && channels != 2)) {
        return OGG_OPUS_ERR_ARG;
    }
    memset(dec, 0, sizeof(*dec));
    dec->sample_rate = sample_rate;
    dec->channels = channels;

    int opus_size = opus_decoder_get_size(channels);
    if (opus_size <= 0) {
        return OGG_OPUS_ERR_INIT;
    }
    dec->decoder = calloc(1, (size_t)opus_size);
    dec->pcm_capacity = (size_t)OPUS_MAX_FRAME_SAMPLES_48K * (size_t)sample_rate / 48000u;
    if (dec->pcm_capacity < 1) {
        dec->pcm_capacity = 1;
    }
    dec->pcm = calloc(dec->pcm_capacity * (size_t)channels, sizeof(int16_t));
    if (!dec->decoder || !dec->pcm) {
        ogg_opus_decoder_free(dec);
        return OGG_OPUS_ERR_NOMEM;
    }
    if (opus_decoder_init((OpusDecoder *)dec->decoder, sample_rate, channels) != OPUS_OK) {
        ogg_opus_decoder_free(dec);
        return OGG_OPUS_ERR_INIT;
    }
    return OGG_OPUS_OK;
}

void ogg_opus_decoder_free(ogg_opus_decoder_t *dec)
{
    if (!dec) {
        return;
    }
    free(dec->pcm);
    free(dec->packet_buf);
    free(dec->ogg_buf);
    free(dec->decoder);
    memset(dec, 0, sizeof(*dec));
}

bool ogg_opus_decoder_complete(const ogg_opus_decoder_t *dec)
{
    return dec && dec->decoder && dec->samples_output && dec->packet_index > 2 &&
           !dec->ogg_len && !dec->packet_len && !dec->skip_remaining;
}

static int decode_packet(ogg_opus_decoder_t *dec, const uint8_t *packet, size_t bytes,
                         ogg_opus_pcm_cb_t cb, void *ctx)
{
    int max_samples = (int)dec->pcm_capacity;  /* opus_decode expects samples per channel */
    int frames = opus_decode((OpusDecoder *)dec->decoder, packet, (opus_int32)bytes,
                             dec->pcm, max_samples, 0);
    if (frames < 0) {
        dec->last_error = frames;
        return OGG_OPUS_ERR_DECODE;
    }
    if (frames == 0) {
        return OGG_OPUS_OK;
    }
    dec->packets_decoded++;
    size_t samples = (size_t)frames * (size_t)dec->channels;
    const int16_t *out = dec->pcm;
    if (dec->skip_remaining) {
        size_t skip = dec->skip_remaining < samples ? dec->skip_remaining : samples;
        out += skip;
        samples -= skip;
        dec->skip_remaining -= (uint32_t)skip;
    }
    if (samples) {
        if (cb) {
            int ret = cb(out, samples, ctx);
            if (ret != 0) {
                dec->last_error = ret;
                return OGG_OPUS_ERR_CALLBACK;
            }
        }
        dec->samples_output += (uint32_t)samples;
    }
    return OGG_OPUS_OK;
}

static int complete_packet(ogg_opus_decoder_t *dec, ogg_opus_pcm_cb_t cb, void *ctx)
{
    const uint8_t *p = dec->packet_buf;
    size_t bytes = dec->packet_len;
    int ret = OGG_OPUS_OK;

    if (dec->packet_index == 0) {
        if (bytes < 19 || memcmp(p, "OpusHead", 8) != 0 || p[9] != dec->channels) {
            return OGG_OPUS_ERR_HEADER;
        }
        dec->pre_skip = read_le16(p + 10);
        dec->skip_remaining = (uint32_t)(((uint64_t)dec->pre_skip * (uint64_t)dec->sample_rate) / 48000u);
    } else if (dec->packet_index == 1) {
        if (bytes < 8 || memcmp(p, "OpusTags", 8) != 0) {
            return OGG_OPUS_ERR_HEADER;
        }
    } else if (bytes) {
        ret = decode_packet(dec, p, bytes, cb, ctx);
    }
    if (ret == OGG_OPUS_OK) {
        dec->packet_index++;
    }
    dec->packet_len = 0;
    return ret;
}

static int process_page(ogg_opus_decoder_t *dec, ogg_opus_pcm_cb_t cb, void *ctx)
{
    const uint8_t *page = dec->ogg_buf;
    uint8_t segments = page[26];
    size_t header_len = OGG_PAGE_HEADER_SIZE + (size_t)segments;
    uint32_t serial = read_le32(page + 14);
    if (memcmp(page, "OggS", 4) != 0 || page[4] != 0) {
        return OGG_OPUS_ERR_OGG;
    }
    /* A single synthesis session can deliver chained Ogg streams. Reset
     * codec prediction and pre-skip only on a new logical stream, never at
     * a network chunk boundary. Keep allocations and cumulative counters. */
    if (dec->have_serial && (page[5] & 0x02u)) {
        if ((page[5] & 0x01u) || dec->packet_len || dec->packet_index < 2 ||
            dec->ogg_len - header_len < 19 || memcmp(page + header_len, "OpusHead", 8)) {
            return OGG_OPUS_ERR_HEADER;
        }
        if (opus_decoder_ctl((OpusDecoder *)dec->decoder, OPUS_RESET_STATE) != OPUS_OK) {
            return OGG_OPUS_ERR_DECODE;
        }
        dec->packet_index = 0;
        dec->serial = serial;
    } else if (!dec->have_serial) {
        dec->serial = serial;
        dec->have_serial = 1;
    } else if (serial != dec->serial) {
        return OGG_OPUS_ERR_OGG;
    }
    bool continued = (page[5] & 0x01u) != 0;
    if (!continued && dec->packet_len) {
        return OGG_OPUS_ERR_OGG;
    }
    if (continued && !dec->packet_len) {
        return OGG_OPUS_ERR_OGG;
    }

    const uint8_t *lacing = page + OGG_PAGE_HEADER_SIZE;
    const uint8_t *body = page + header_len;
    for (size_t i = 0; i < segments; i++) {
        size_t piece = lacing[i];
        /* A single packet can span pages. Keep 64 KiB as the hard limit
         * defined by the Ogg lacing format. */
        int rr = reserve(&dec->packet_buf, &dec->packet_cap,
                         dec->packet_len + piece, OGG_MAX_PAGE_SIZE);
        if (rr != OGG_OPUS_OK) {
            return rr;
        }
        if (piece) {
            memcpy(dec->packet_buf + dec->packet_len, body, piece);
            dec->packet_len += piece;
            body += piece;
        }
        if (piece < 255) {
            int ret = complete_packet(dec, cb, ctx);
            if (ret != OGG_OPUS_OK) {
                return ret;
            }
        }
    }
    dec->pages_seen++;
    dec->ogg_len = 0;
    return OGG_OPUS_OK;
}

int ogg_opus_decoder_feed(ogg_opus_decoder_t *dec, const uint8_t *data, size_t len,
                          ogg_opus_pcm_cb_t cb, void *ctx)
{
    if (!dec || !dec->decoder || (!data && len)) {
        return OGG_OPUS_ERR_ARG;
    }
    /*
     * Assemble only the page currently being received, never the whole feed
     * chunk. A single TTSResponse can contain a full short sentence (~8 KiB)
     * or many Ogg pages; copying that whole message into a growable scratch
     * arena fragmented the C3 heap. Here ogg_buf stays around ~1 KiB for
     * Doubao's small pages even when data is tens of KiB.
    */
    size_t off = 0;
    for (;;) {
        size_t target;
        if (dec->ogg_len < OGG_PAGE_HEADER_SIZE) {
            target = OGG_PAGE_HEADER_SIZE;
        } else {
            size_t segments = dec->ogg_buf[26];
            size_t header_len = OGG_PAGE_HEADER_SIZE + segments;
            if (dec->ogg_len < header_len) {
                target = header_len;
            } else {
                size_t body_len = 0;
                for (size_t i = 0; i < segments; i++) {
                    body_len += dec->ogg_buf[OGG_PAGE_HEADER_SIZE + i];
                }
                target = header_len + body_len;
            }
        }
        if (dec->ogg_len == target) {
            int ret = process_page(dec, cb, ctx);
            if (ret != OGG_OPUS_OK) {
                return ret;
            }
            continue;
        }
        if (off >= len) {
            break;
        }
        int rr = reserve(&dec->ogg_buf, &dec->ogg_cap, target, OGG_MAX_PAGE_SIZE);
        if (rr != OGG_OPUS_OK) {
            return rr;
        }
        size_t need = target - dec->ogg_len;
        size_t take = len - off < need ? len - off : need;
        memcpy(dec->ogg_buf + dec->ogg_len, data + off, take);
        dec->ogg_len += take;
        off += take;
    }
    return OGG_OPUS_OK;
}

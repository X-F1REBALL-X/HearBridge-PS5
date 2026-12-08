/* libfreeaptx adapter: 16-bit stereo PCM -> aptX / aptX HD / aptX LL.
 *
 * libfreeaptx works on 24-bit signed stereo in LLLRRR order and encodes
 * four frames per call. Classic aptX and aptX LL share the same 4-byte
 * block; aptX HD emits 6 bytes per block. */
#include "aptx_enc.h"

#include "aptx.h"

#include <stdlib.h>
#include <string.h>

#include <freeaptx.h>

#define HB_APTX_BLOCK 4

struct hb_aptx_enc {
    struct aptx_context *ctx;
    int codec;
    int pending;                  /* frames waiting in pending_pcm[] */
    int16_t pending_pcm[HB_APTX_BLOCK * 2];
};

static void pcm_block_to_s24(const int16_t *pcm, uint8_t out[24])
{
    int i, ch;

    for (i = 0; i < HB_APTX_BLOCK; i++) {
        for (ch = 0; ch < 2; ch++) {
            int32_t s = (int32_t)pcm[i * 2 + ch] * 256;
            uint8_t *p = out + (i * 2 + ch) * 3;
            p[0] = (uint8_t)s;
            p[1] = (uint8_t)(s >> 8);
            p[2] = (uint8_t)(s >> 16);
        }
    }
}

hb_aptx_enc *hb_aptx_open(int codec, int sample_rate)
{
    hb_aptx_enc *e;

    if (!hb_aptx_is_codec(codec) || sample_rate != 48000) return NULL;
    e = calloc(1, sizeof *e);
    if (!e) return NULL;
    e->ctx = aptx_init(codec == HB_CODEC_APTX_HD);
    if (!e->ctx) {
        free(e);
        return NULL;
    }
    e->codec = codec;
    return e;
}

void hb_aptx_close(hb_aptx_enc *e)
{
    if (!e) return;
    aptx_finish(e->ctx);
    free(e);
}

int hb_aptx_encode(hb_aptx_enc *e, const int16_t *pcm, int frames, int *used,
                   uint8_t *out, size_t out_max, int *blocks)
{
    int off = 0;

    if (used) *used = 0;
    if (blocks) *blocks = 0;
    if (!e || !pcm || !out || frames < 0 || out_max < 6) return -1;

    while (off < frames) {
        int take = HB_APTX_BLOCK - e->pending;
        uint8_t s24[24];
        size_t processed = 0, written = 0;

        if (take > frames - off) take = frames - off;
        memcpy(e->pending_pcm + e->pending * 2, pcm + off * 2,
               (size_t)take * 2 * sizeof(int16_t));
        e->pending += take;
        off += take;
        if (e->pending < HB_APTX_BLOCK) break;

        pcm_block_to_s24(e->pending_pcm, s24);
        e->pending = 0;
        processed = aptx_encode(e->ctx, s24, sizeof s24, out, out_max,
                                &written);
        if (processed != sizeof s24) {
            if (used) *used = off;
            return -1;
        }
        if (used) *used = off;
        if (written > 0) {
            if (blocks) *blocks = 1;
            return (int)written;
        }
    }
    if (used) *used = off;
    return 0;
}

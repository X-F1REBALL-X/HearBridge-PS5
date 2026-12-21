/* LHDC v5 codec glue: AVDTP capability parse/build and the encoder
 * wrapper. See lhdc.h for the byte layout. Developed by X-F1REBALL-X. */
#include "lhdc.h"

#include "../third_party/lhdcv5/include/lhdcv5_enc.h"

#include <stdlib.h>
#include <string.h>

static const int g_kbps[9] = { 64, 160, 192, 256, 320, 400, 500, 900, 1000 };

static int max_field_to_kbps(uint8_t p7)
{
    switch (p7 & LHDC_MAX_MASK) {
    case LHDC_MAX_400: return 400;
    case LHDC_MAX_500: return 500;
    case LHDC_MAX_900: return 900;
    default: return 1000;          /* no upper limit */
    }
}

static int min_field_to_kbps(uint8_t p7)
{
    switch (p7 & LHDC_MIN_MASK) {
    case LHDC_MIN_160: return 160;
    case LHDC_MIN_256: return 256;
    case LHDC_MIN_400: return 400;
    default: return 64;            /* no lower limit */
    }
}

/* Highest index whose bitrate is <= the sink's ceiling. */
static int quality_max_for(int max_kbps)
{
    int i, q = 0;
    for (i = 0; i <= LHDC_Q_MAX; i++)
        if (g_kbps[i] <= max_kbps) q = i;
    return q;
}

/* Lowest index whose bitrate is >= the sink's floor. */
static int quality_min_for(int min_kbps)
{
    int i;
    for (i = 0; i <= LHDC_Q_MAX; i++)
        if (g_kbps[i] >= min_kbps) return i;
    return LHDC_Q_MAX;
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

int lhdc_parse_cie(const uint8_t *cie, int len, lhdc_config *out, const char **why)
{
    const char *dummy;
    int bits, qmin, qmax;

    if (!why) why = &dummy;
    *why = NULL;
    if (!cie || !out) {
        *why = "no LHDC capability";
        return 0;
    }
    if (len < LHDC_CIE_LEN || cie[LHDC_CIE_H0] != LHDC_CIE_LOSC_VAL) {
        *why = "the LHDC codec element has the wrong length";
        return 0;
    }
    if ((cie[LHDC_CIE_MEDIA] >> 4) != 0 || cie[LHDC_CIE_CODEC] != 0xFF) {
        *why = "the vendor element is not an audio non-A2DP codec";
        return 0;
    }
    if (le32(cie + LHDC_CIE_VENDOR) != LHDC_VENDOR_ID ||
        (uint32_t)(cie[LHDC_CIE_CODEC_ID] | (cie[LHDC_CIE_CODEC_ID + 1] << 8)) != LHDC_CODEC_ID) {
        *why = "the vendor/codec id is not Savitech LHDC v5";
        return 0;
    }
    if (!(cie[LHDC_CIE_RATE] & LHDC_RATE_48000)) {
        *why = (cie[LHDC_CIE_RATE] & LHDC_RATE_44100)
                       ? "the headset takes 44.1 kHz LHDC but not 48 kHz (no resampler)"
                       : "the headset takes no 48 kHz LHDC";
        return 0;
    }
    if (!(cie[LHDC_CIE_VER] & LHDC_FRAME_LEN_5MS)) {
        *why = "the headset does not take 5 ms LHDC frames";
        return 0;
    }
    if ((cie[LHDC_CIE_VER] & LHDC_VER_MASK) != LHDC_VER_1) {
        *why = "the headset does not take LHDC v5 (subversion 1)";
        return 0;
    }
    bits = cie[LHDC_CIE_FMT];
    if (bits & LHDC_FMT_16)
        bits = 16;
    else if (bits & LHDC_FMT_24)
        bits = 24;
    else {
        *why = "the headset takes neither 16- nor 24-bit LHDC";
        return 0;
    }

    memset(out, 0, sizeof *out);
    memcpy(out->cfg, cie, LHDC_CIE_LEN);
    out->sample_rate = 48000;
    out->bits = bits;
    out->max_kbps = max_field_to_kbps(cie[LHDC_CIE_FMT]);
    out->min_kbps = min_field_to_kbps(cie[LHDC_CIE_FMT]);
    out->ll = (cie[LHDC_CIE_FEAT] & LHDC_FEAT_LL) != 0;
    qmax = quality_max_for(out->max_kbps);
    qmin = quality_min_for(out->min_kbps);
    if (qmin > qmax) qmin = qmax;
    out->quality_min = qmin;
    out->quality_max = qmax;
    out->quality = qmax;
    /* Start low (256 kbps) and let ABR probe upward. A USB Bluetooth
     * adapter saturates near 100 media packets/s; at 400-500 kbps LHDC
     * needs two 5 ms frames per 679-byte MTU, i.e. ~100 packets/s, and
     * drops at connect. 256 kbps packs four frames (50 packets/s). */
    if (out->quality > LHDC_Q_LOW3 && qmin <= LHDC_Q_LOW3)
        out->quality = LHDC_Q_LOW3;
    return 1;
}

int lhdc_build_config(const uint8_t *caps, int len, lhdc_config *out, const char **why)
{
    int max_field;

    if (!lhdc_parse_cie(caps, len, out, why)) return 0;
    max_field = caps[LHDC_CIE_FMT] & (LHDC_MAX_MASK | LHDC_MIN_MASK);

    /* One fixed configuration: 48 kHz, the best PCM depth the sink takes,
     * the sink's own min/max rate range, v5, 5 ms frames, no optional
     * features (we do not use low-latency 10 ms or lossless). */
    memset(out->cfg, 0, sizeof out->cfg);
    out->cfg[LHDC_CIE_H0] = LHDC_CIE_LOSC_VAL;
    out->cfg[LHDC_CIE_MEDIA] = 0 << 4;         /* audio (AVDTP media type 0) */
    out->cfg[LHDC_CIE_CODEC] = 0xFF;           /* non-A2DP */
    out->cfg[LHDC_CIE_VENDOR + 0] = LHDC_VENDOR_ID & 0xFF;
    out->cfg[LHDC_CIE_VENDOR + 1] = (LHDC_VENDOR_ID >> 8) & 0xFF;
    out->cfg[LHDC_CIE_VENDOR + 2] = (LHDC_VENDOR_ID >> 16) & 0xFF;
    out->cfg[LHDC_CIE_VENDOR + 3] = (LHDC_VENDOR_ID >> 24) & 0xFF;
    out->cfg[LHDC_CIE_CODEC_ID + 0] = LHDC_CODEC_ID & 0xFF;
    out->cfg[LHDC_CIE_CODEC_ID + 1] = (LHDC_CODEC_ID >> 8) & 0xFF;
    out->cfg[LHDC_CIE_RATE] = LHDC_RATE_48000;
    out->cfg[LHDC_CIE_FMT] = (uint8_t)((out->bits == 16 ? LHDC_FMT_16 : LHDC_FMT_24) | max_field);
    out->cfg[LHDC_CIE_VER] = LHDC_VER_1 | LHDC_FRAME_LEN_5MS;
    out->cfg[LHDC_CIE_FEAT] = 0;
    out->cfg[LHDC_CIE_P10] = 0;                /* lossless raw 48K: off */
    out->sample_rate = 48000;
    out->ll = 0;
    return 1;
}

static int quality_kbps(int q)
{
    if (q < 0) q = 0;
    if (q > LHDC_Q_MAX) q = LHDC_Q_MAX;
    return g_kbps[q];
}

int lhdc_quality_kbps(int quality)
{
    return quality_kbps(quality);
}

struct lhdc_enc {
    lhdcv5_enc_t *h;
    int block;
    int bits;
    int quality, quality_min, quality_max;
    int media_max;
    int16_t carry[960 * 2];
    int carry_n;
    uint8_t pcm24[960 * 2 * 3];
};

lhdc_enc *lhdc_enc_open(const lhdc_config *cfg, int media_payload_max)
{
    lhdc_enc *e;
    uint32_t block = 0;
    int ret;

    if (!cfg || (cfg->bits != 16 && cfg->bits != 24)) return NULL;
    if (cfg->sample_rate != 48000) return NULL;
    if (media_payload_max < (int)LHDC_MTU_MIN) return NULL;

    e = (lhdc_enc *)calloc(1, sizeof *e);
    if (!e) return NULL;
    e->h = lhdcv5_enc_new(LHDC_VERSION_1);
    if (!e->h) {
        free(e);
        return NULL;
    }
    e->bits = cfg->bits;
    e->media_max = media_payload_max;
    e->quality_min = cfg->quality_min;
    e->quality_max = cfg->quality_max;
    /* A 5 ms LHDC frame cannot be split across media packets. Drop the
     * ceiling until one frame fits (900 kbps is ~563 bytes, 1000 ~625). */
    while (e->quality_max > e->quality_min &&
           quality_kbps(e->quality_max) * 5 / 8 + 8 > media_payload_max)
        e->quality_max--;
    if (quality_kbps(e->quality_min) * 5 / 8 + 8 > media_payload_max) {
        lhdcv5_enc_free(e->h);
        free(e);
        return NULL;
    }
    e->quality = cfg->quality > e->quality_max ? e->quality_max
                 : cfg->quality < e->quality_min ? e->quality_min
                                                   : cfg->quality;
    ret = lhdcv5_enc_init_encoder(e->h, LHDC_SR_48000HZ,
                                  cfg->bits == 16 ? LHDCBT_SMPL_FMT_S16 : LHDCBT_SMPL_FMT_S24,
                                  (uint32_t)e->quality, (uint32_t)media_payload_max,
                                  LHDC_ENC_INTERVAL_20MS);
    if (ret != LHDC_FRET_SUCCESS) {
        lhdcv5_enc_free(e->h);
        free(e);
        return NULL;
    }
    /* The encoder accepts indexes up to 12, but at 48 kHz the core only
     * produces up to 1 Mbps; keep the sink's advertised range. */
    if (e->quality_max >= LHDC_Q_LOW)
        (void)lhdcv5_enc_set_max_bitrate_index(e->h, (uint32_t)e->quality_max);
    (void)lhdcv5_enc_set_min_bitrate_index(e->h, (uint32_t)e->quality_min);
    if (lhdcv5_enc_get_block_size(e->h, &block) != LHDC_FRET_SUCCESS || block == 0 ||
        block > 960) {
        /* carry[] / pcm24[] hold one block; 960 = the largest (192 kHz, 5 ms).
         * At our fixed 48 kHz it is 240, so this only guards against a future
         * rate change feeding a bigger block than the buffers can hold. */
        lhdcv5_enc_free(e->h);
        free(e);
        return NULL;
    }
    e->block = (int)block;
    return e;
}

void lhdc_enc_close(lhdc_enc *e)
{
    if (!e) return;
    if (e->h) {
        lhdcv5_enc_free(e->h);
        e->h = NULL;
    }
    free(e);
}

int lhdc_enc_block(const lhdc_enc *e)
{
    return e ? e->block : 0;
}

int lhdc_enc_quality(const lhdc_enc *e)
{
    return e ? e->quality : 0;
}

int lhdc_enc_quality_min(const lhdc_enc *e)
{
    return e ? e->quality_min : 0;
}

int lhdc_enc_quality_max(const lhdc_enc *e)
{
    return e ? e->quality_max : 0;
}

int lhdc_enc_kbps(const lhdc_enc *e)
{
    return e ? quality_kbps(e->quality) : 0;
}

int lhdc_enc_set_quality(lhdc_enc *e, int quality)
{
    if (!e || !e->h) return 0;
    if (quality < e->quality_min) quality = e->quality_min;
    if (quality > e->quality_max) quality = e->quality_max;
    if (quality == e->quality) return 1;
    if (lhdcv5_enc_set_bitrate_index(e->h, (uint32_t)quality, true) != LHDC_FRET_SUCCESS)
        return 0;
    e->quality = quality;
    return 1;
}

int lhdc_enc_feed(lhdc_enc *e, const int16_t *pcm, int frames, int *consumed,
                  uint8_t *out, int out_max, int *len, int *frames_out)
{
    int took = 0;
    uint32_t written = 0, nf = 0;
    const uint8_t *in;
    size_t in_len;

    *consumed = 0;
    *len = 0;
    *frames_out = 0;
    if (!e || !e->h || !pcm || !out || !len || !frames_out) return -1;

    while (took < frames && e->carry_n < e->block) {
        int n = frames - took;
        if (n > e->block - e->carry_n) n = e->block - e->carry_n;
        memcpy(e->carry + e->carry_n * 2, pcm + took * 2, (size_t)n * 4);
        e->carry_n += n;
        took += n;
    }
    *consumed = took;
    if (e->carry_n < e->block) return 0;
    e->carry_n = 0;

    if (e->bits == 16) {
        in = (const uint8_t *)e->carry;
        in_len = (size_t)e->block * 4;
    } else {
        int i;
        for (i = 0; i < e->block * 2; i++) {
            int32_t v = (int32_t)e->carry[i] * 256;   /* s16 -> packed s24 */
            e->pcm24[i * 3 + 0] = (uint8_t)v;
            e->pcm24[i * 3 + 1] = (uint8_t)(v >> 8);
            e->pcm24[i * 3 + 2] = (uint8_t)(v >> 16);
        }
        in = e->pcm24;
        in_len = (size_t)e->block * 2 * 3;
    }
    if (lhdcv5_enc_encode(e->h, in, in_len, out, (size_t)out_max, &written, &nf) !=
        LHDC_FRET_SUCCESS)
        return -1;
    if (written > (uint32_t)e->media_max || written > (uint32_t)out_max)
        return -1;
    if (written == 0) return 0;
    if (nf == 0) return -1;
    *len = (int)written;
    *frames_out = (int)nf;
    return 1;
}

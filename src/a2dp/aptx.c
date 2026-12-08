/* aptX family A2DP wire helpers. See aptx.h. */
#include "aptx.h"

#include <string.h>

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static unsigned le16(const uint8_t *p)
{
    return (unsigned)p[0] | ((unsigned)p[1] << 8);
}

int hb_aptx_parse_caps(const uint8_t *caps, int len, hb_aptx_caps *out)
{
    int i = 0, found = 0;

    if (out) memset(out, 0, sizeof *out);
    if (!caps || len <= 0 || !out) return 0;
    while (i + 1 < len) {
        unsigned char cat = caps[i];
        unsigned char clen = caps[i + 1];
        if (i + 2 + clen > len) break;
        if (cat == 0x07 && clen >= 8) {
            const uint8_t *d = caps + i + 4;
            unsigned media = (unsigned)((caps[i + 2] >> 4) & 0x0F);
            unsigned codec_type = caps[i + 3];
            uint32_t vendor;
            unsigned codec;
            int cfg_len;

            if (media != 0 || codec_type != 0xFF) goto next;
            vendor = le32(d);
            codec = le16(d + 4);
            cfg_len = (int)clen - 8;

            if (vendor == HB_APTX_VENDOR_ID && codec == HB_APTX_CODEC_ID &&
                cfg_len >= 1) {
                out->have_classic = 1;
                out->classic[0] = d[6];
                found |= 1 << HB_CODEC_APTX;
            } else if (vendor == HB_APTX_HD_VENDOR_ID &&
                       codec == HB_APTX_HD_CODEC_ID && cfg_len >= 5) {
                out->have_hd = 1;
                memcpy(out->hd, d + 6, 5);
                found |= 1 << HB_CODEC_APTX_HD;
            } else if (vendor == HB_APTX_LL_VENDOR_ID &&
                       codec == HB_APTX_LL_CODEC_ID && cfg_len >= 11) {
                out->have_ll = 1;
                memcpy(out->ll, d + 6, 11);
                found |= 1 << HB_CODEC_APTX_LL;
            }
        }
    next:
        i += 2 + clen;
    }
    return found;
}

static int aptx_vendor(int codec, uint32_t *vendor, unsigned *id, int *cfg_len)
{
    switch (codec) {
    case HB_CODEC_APTX:
        *vendor = HB_APTX_VENDOR_ID; *id = HB_APTX_CODEC_ID;
        *cfg_len = 1; return 1;
    case HB_CODEC_APTX_HD:
        *vendor = HB_APTX_HD_VENDOR_ID; *id = HB_APTX_HD_CODEC_ID;
        *cfg_len = 5; return 1;
    case HB_CODEC_APTX_LL:
        *vendor = HB_APTX_LL_VENDOR_ID; *id = HB_APTX_LL_CODEC_ID;
        *cfg_len = 11; return 1;
    default:
        return 0;
    }
}

int hb_aptx_build_ie(uint8_t *out, int codec, const uint8_t *cfg, int cfg_len)
{
    uint32_t vendor;
    unsigned id;
    int want;

    if (!out || !cfg) return 0;
    if (!aptx_vendor(codec, &vendor, &id, &want) || cfg_len != want)
        return 0;
    out[0] = 0x07;
    out[1] = (uint8_t)(8 + cfg_len);
    out[2] = 0x00;                 /* audio */
    out[3] = 0xFF;                 /* non-A2DP / vendor */
    out[4] = (uint8_t)vendor;
    out[5] = (uint8_t)(vendor >> 8);
    out[6] = (uint8_t)(vendor >> 16);
    out[7] = (uint8_t)(vendor >> 24);
    out[8] = (uint8_t)id;
    out[9] = (uint8_t)(id >> 8);
    memcpy(out + 10, cfg, (size_t)cfg_len);
    return 10 + cfg_len;
}

int hb_aptx_pick(const hb_aptx_caps *caps, int codec, uint8_t cfg[11],
                 int *cfg_len, const char **why)
{
    const uint8_t *peer;
    int have, len;

    if (why) *why = NULL;
    if (cfg_len) *cfg_len = 0;
    if (!caps || !cfg) return 0;

    switch (codec) {
    case HB_CODEC_APTX:
        have = caps->have_classic; peer = caps->classic; len = 1; break;
    case HB_CODEC_APTX_HD:
        have = caps->have_hd; peer = caps->hd; len = 5; break;
    case HB_CODEC_APTX_LL:
        have = caps->have_ll; peer = caps->ll; len = 11; break;
    default:
        if (why) *why = "not an aptX codec";
        return 0;
    }
    if (!have) {
        if (why) *why = "the headset does not advertise this aptX variant";
        return 0;
    }
    if (!(peer[0] & HB_APTX_RATE_48000)) {
        if (why) *why = (peer[0] & HB_APTX_RATE_44100)
            ? "the headset takes 44.1 kHz AptX but not 48 kHz (no resampler)"
            : "the headset takes no 48 kHz aptX";
        return 0;
    }
    if (!(peer[0] & HB_APTX_CH_STEREO)) {
        if (why) *why = "the headset takes mono aptX only (no downmix)";
        return 0;
    }

    if (codec == HB_CODEC_APTX_LL) {
        /* LL echoes the peer's own 11-byte block; only the channel/rate
         * bits are ours to patch. The rest carries Qualcomm latency
         * parameters that must be sent back unchanged. */
        memcpy(cfg, peer, 11);
        cfg[0] = (uint8_t)((peer[0] & ~0x33U) |
                           HB_APTX_RATE_48000 | HB_APTX_CH_STEREO);
    } else {
        memset(cfg, 0, 11);
        cfg[0] = (uint8_t)(HB_APTX_RATE_48000 | HB_APTX_CH_STEREO);
        if (codec == HB_CODEC_APTX_HD) {
            /* bytes 1..4 stay zero: the driver clears them too. */
        }
    }
    if (cfg_len) *cfg_len = len;
    return 1;
}

int hb_aptx_is_codec(int codec)
{
    return codec == HB_CODEC_APTX || codec == HB_CODEC_APTX_HD ||
           codec == HB_CODEC_APTX_LL;
}

int hb_aptx_frame_bytes(int codec)
{
    switch (codec) {
    case HB_CODEC_APTX:
    case HB_CODEC_APTX_LL:
        return 4;
    case HB_CODEC_APTX_HD:
        return 6;
    default:
        return 0;
    }
}

int hb_aptx_kbps(int codec, int sample_rate)
{
    int bytes = hb_aptx_frame_bytes(codec);
    if (bytes <= 0 || sample_rate <= 0) return 0;
    /* The block is 4 samples and `bytes` output bytes: fixed 6:1 (aptX /
     * LL) or 4:1 (HD) against 24-bit stereo input. */
    return sample_rate * bytes * 2 / 1000;
}

const char *hb_aptx_name(int codec)
{
    switch (codec) {
    case HB_CODEC_APTX:     return "aptX";
    case HB_CODEC_APTX_HD:  return "aptX HD";
    case HB_CODEC_APTX_LL:  return "aptX LL";
    default:                return "aptX";
    }
}

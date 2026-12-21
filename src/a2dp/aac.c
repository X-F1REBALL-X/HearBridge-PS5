/* A2DP MPEG-2,4 AAC wire format: parse the sink's Media Codec capability,
 * pick 48 kHz stereo AAC-LC, and build the element for SET_CONFIGURATION.
 * Pure (no encoder, no allocation). SPDX-License-Identifier: GPL-3.0-or-later */
#include "aac.h"

/* One Media Codec element, from its first content octet (media type).
 * clen is the LOSC (octets after the length byte). Returns 1 if it is an
 * MPEG-2,4 AAC element we understood. */
static int parse_elem(const uint8_t *e, int clen, hb_aac_caps *out)
{
    if (clen < HB_AAC_LOSC)                  /* media type + codec type + 6 */
        return 0;
    if ((e[0] >> 4) != 0 || e[1] != HB_AAC_CODEC_TYPE)   /* audio, AAC */
        return 0;
    out->present = 1;
    out->obj_mask = e[2];
    out->freq_mask = (uint16_t)(((uint16_t)e[3] << 4) | (e[4] >> 4));
    out->chan_mask = e[4] & 0x0C;
    out->vbr = (e[5] & HB_AAC_VBR) != 0;
    out->max_bitrate = ((uint32_t)(e[5] & 0x7F) << 16) |
                       ((uint32_t)e[6] << 8) | e[7];
    return 1;
}

int hb_aac_parse_caps(const uint8_t *caps, int len, hb_aac_caps *out)
{
    int i = 0;
    if (!caps || !out)
        return 0;
    out->present = 0;
    while (i + 1 < len) {
        uint8_t cat = caps[i];
        uint8_t clen = caps[i + 1];
        if (i + 2 + clen > len)
            break;
        if (cat == 0x07 && parse_elem(caps + i + 2, clen, out))
            return 1;
        i += 2 + clen;
    }
    return 0;
}

int hb_aac_pick(const hb_aac_caps *caps, uint32_t target_bitrate,
                hb_aac_config *out, const char **why)
{
    const char *dummy;
    if (!why)
        why = &dummy;
    *why = 0;
    if (!caps || !caps->present) {
        *why = "no AAC capability";
        return 0;
    }
    /* AAC-LC only: prefer the MPEG-4 object type, fall back to MPEG-2. */
    if (caps->obj_mask & HB_AAC_OT_MPEG4_LC)
        out->obj = HB_AAC_OT_MPEG4_LC;
    else if (caps->obj_mask & HB_AAC_OT_MPEG2_LC)
        out->obj = HB_AAC_OT_MPEG2_LC;
    else {
        *why = "the sink does not offer AAC-LC";
        return 0;
    }
    if (!(caps->freq_mask & HB_AAC_FREQ_48000)) {
        *why = "the sink does not take 48 kHz AAC (no resampler)";
        return 0;
    }
    if (!(caps->chan_mask & HB_AAC_CHAN_2)) {
        *why = "the sink does not take 2-channel AAC";
        return 0;
    }
    out->freq = HB_AAC_FREQ_48000;
    out->chan = HB_AAC_CHAN_2;
    /* Clamp the target to the sink's ceiling when it gave one. VBR is used
     * only if both sides allow it; the bit rate field is still the cap. */
    if (caps->max_bitrate && target_bitrate > caps->max_bitrate)
        target_bitrate = caps->max_bitrate;
    if (target_bitrate == 0)
        target_bitrate = 256000;
    out->bitrate = target_bitrate;
    /* vo-aacenc is CBR with a bit reservoir, never VBR: say so, whatever
     * the sink allows. The bit rate field is then the stream's rate. */
    out->vbr = 0;
    hb_aac_build_ie(out, out->ie);
    return 1;
}

int hb_aac_build_ie(const hb_aac_config *cfg, uint8_t out[HB_AAC_IE_LEN])
{
    out[0] = 0x07;                           /* Media Codec capability */
    out[1] = HB_AAC_LOSC;                    /* 8 octets follow */
    out[2] = 0x00;                           /* media type: audio */
    out[3] = HB_AAC_CODEC_TYPE;              /* MPEG-2,4 AAC */
    out[4] = cfg->obj;
    out[5] = (uint8_t)(cfg->freq >> 4);              /* freq bits 11..4 */
    out[6] = (uint8_t)(((cfg->freq & 0x0F) << 4) |   /* freq bits 3..0 */
                       (cfg->chan & 0x0C));          /* channels, RFA = 0 */
    out[7] = (uint8_t)((cfg->vbr ? HB_AAC_VBR : 0) |
                       ((cfg->bitrate >> 16) & 0x7F));
    out[8] = (uint8_t)(cfg->bitrate >> 8);
    out[9] = (uint8_t)(cfg->bitrate);
    return HB_AAC_IE_LEN;
}

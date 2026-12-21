/* A2DP MPEG-2,4 AAC codec: the AVDTP Media Codec capability element,
 * negotiation and the fixed 48 kHz stereo AAC-LC choice. Wire format only;
 * the encoder lives in aac_enc.c.
 *
 * Media Codec capability (service category 0x07), 8 content octets:
 *   [0] media type (audio = 0x00, upper nibble)
 *   [1] media codec type: MPEG-2,4 AAC = 0x02
 *   [2] object type bits (MPEG-2/4 AAC LC, LTP, scalable)
 *   [3] sampling frequency, bits 11..4
 *   [4] sampling frequency bits 3..0 (upper nibble) | channels | RFA
 *   [5] VBR (bit 7) | bit rate bits 22..16
 *   [6] bit rate bits 15..8
 *   [7] bit rate bits 7..0
 * Layout confirmed against BlueZ a2dp-codecs.h (a2dp_aac_t) and the A2DP
 * 1.3 MPEG-2,4 AAC section.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef HEARBRIDGE_AAC_H
#define HEARBRIDGE_AAC_H

#include <stdint.h>

/* Full Media Codec element on the wire: category + LOSC + 8 octets. */
#define HB_AAC_IE_LEN 10
#define HB_AAC_LOSC   8          /* octets after the LOSC byte */
#define HB_AAC_CODEC_TYPE 0x02   /* MPEG-2,4 AAC */

/* Object type, octet [2] (one-hot mask). We only encode AAC-LC. */
enum {
    HB_AAC_OT_MPEG2_LC = 0x80,
    HB_AAC_OT_MPEG4_LC = 0x40,
    HB_AAC_OT_MPEG4_LTP = 0x20,
    HB_AAC_OT_MPEG4_SCA = 0x10,
};

/* Sampling frequency, the 12-bit field (octet[3] = bits 11..4, octet[4]
 * upper nibble = bits 3..0). One-hot, BlueZ values. */
enum {
    HB_AAC_FREQ_8000   = 0x0800,
    HB_AAC_FREQ_11025  = 0x0400,
    HB_AAC_FREQ_12000  = 0x0200,
    HB_AAC_FREQ_16000  = 0x0100,
    HB_AAC_FREQ_22050  = 0x0080,
    HB_AAC_FREQ_24000  = 0x0040,
    HB_AAC_FREQ_32000  = 0x0020,
    HB_AAC_FREQ_44100  = 0x0010,
    HB_AAC_FREQ_48000  = 0x0008,
    HB_AAC_FREQ_64000  = 0x0004,
    HB_AAC_FREQ_88200  = 0x0002,
    HB_AAC_FREQ_96000  = 0x0001,
};

/* Channels, octet[4] bits 3..2 (one-hot). */
enum {
    HB_AAC_CHAN_1 = 0x08,
    HB_AAC_CHAN_2 = 0x04,
};

#define HB_AAC_VBR 0x80          /* octet[5] bit 7 */

/* What the sink advertised (masks, not a selection). */
typedef struct {
    int present;
    uint8_t obj_mask;            /* HB_AAC_OT_* bits */
    uint16_t freq_mask;          /* HB_AAC_FREQ_* bits */
    uint8_t chan_mask;           /* HB_AAC_CHAN_* bits */
    int vbr;                     /* sink allows VBR */
    uint32_t max_bitrate;        /* sink's advertised ceiling, 0 = unspecified */
} hb_aac_caps;

/* The 48 kHz stereo AAC-LC configuration HearBridge streams. */
typedef struct {
    uint8_t obj;                 /* chosen object type bit */
    uint16_t freq;               /* HB_AAC_FREQ_48000 */
    uint8_t chan;                /* HB_AAC_CHAN_2 */
    int vbr;                     /* use VBR */
    uint32_t bitrate;            /* bits/s for the encoder */
    uint8_t ie[HB_AAC_IE_LEN];   /* the element to send in SET_CONFIGURATION */
} hb_aac_config;

/* Find and decode the MPEG-2,4 AAC element in a service capability list.
 * Returns 1 when found, 0 otherwise. Pure. */
int hb_aac_parse_caps(const uint8_t *caps, int len, hb_aac_caps *out);

/* Choose 48 kHz stereo AAC-LC from the sink's masks. Returns 1 and fills
 * *out, or 0 and sets *why. target_bitrate is clamped to the sink ceiling.
 * Pure. */
int hb_aac_pick(const hb_aac_caps *caps, uint32_t target_bitrate,
                hb_aac_config *out, const char **why);

/* Build the 10-byte Media Codec element (category 0x07 + LOSC + 8) from a
 * chosen config into out[HB_AAC_IE_LEN]. Returns the length written. */
int hb_aac_build_ie(const hb_aac_config *cfg, uint8_t out[HB_AAC_IE_LEN]);

#endif

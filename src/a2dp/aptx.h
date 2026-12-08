/* aptX family (Qualcomm/CSR) A2DP codec: capability elements, negotiation
 * and packet geometry. Wire format only - the encoder lives in aptx_enc.c.
 *
 * The Media Codec capability elements are
 *   aptX     07 09 00 FF 4F 00 00 00 01 00 <cfg1>
 *   aptX HD  07 0D 00 FF D7 00 00 00 24 00 <cfg5>
 *   aptX LL  07 13 00 FF 0A 00 00 00 02 00 <cfg11>
 * as documented in the AltA2DP analysis (docs/11-aptx-family.md).
 * SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef HEARBRIDGE_APTX_H
#define HEARBRIDGE_APTX_H

#include "hsprefs.h"

#include <stdint.h>

#define HB_APTX_VENDOR_ID     0x0000004FU   /* aptX */
#define HB_APTX_CODEC_ID      0x0001U
#define HB_APTX_HD_VENDOR_ID  0x000000D7U   /* aptX HD */
#define HB_APTX_HD_CODEC_ID   0x0024U
#define HB_APTX_LL_VENDOR_ID  0x0000000AU   /* aptX Low Latency */
#define HB_APTX_LL_CODEC_ID   0x0002U

/* AVDTP Media Codec element sizes, category and length included. */
#define HB_APTX_IE_LEN     11
#define HB_APTX_HD_IE_LEN  15
#define HB_APTX_LL_IE_LEN  21

/* One-hot channel/rate bits in the low config octet. aptX has only mono
 * and stereo; the rate is 44.1 or 48 kHz. HearBridge captures 48 kHz and
 * has no resampler, so only 48 kHz stereo is offered. */
enum {
    HB_APTX_CH_MONO     = 0x01,
    HB_APTX_CH_STEREO   = 0x02,
    HB_APTX_RATE_44100  = 0x20,
    HB_APTX_RATE_48000  = 0x10,
};

/* The sink's advertised options for each variant. The legacy byte arrays
 * hold the vendor payload after the codec id (1, 5 and 11 bytes). */
typedef struct {
    int have_classic;
    uint8_t classic[1];
    int have_hd;
    uint8_t hd[5];
    int have_ll;
    uint8_t ll[11];
} hb_aptx_caps;

/* Find and decode all aptX-family elements in a service capability list.
 * Returns a bitmask of HB_CODEC_APTX / _APTX_HD / _APTX_LL found. */
int hb_aptx_parse_caps(const uint8_t *caps, int len, hb_aptx_caps *out);

/* Build the Media Codec element for SET_CONFIGURATION. Returns its total
 * length, or 0 for an unknown codec / wrong config length. */
int hb_aptx_build_ie(uint8_t *out, int codec, const uint8_t *cfg, int cfg_len);

/* Choose 48 kHz stereo for `codec`. Fills cfg/cfg_len and returns 1, or
 * returns 0 and sets *why. Pure. */
int hb_aptx_pick(const hb_aptx_caps *caps, int codec, uint8_t cfg[11],
                 int *cfg_len, const char **why);

/* 1 for HB_CODEC_APTX / _HD / _LL. */
int hb_aptx_is_codec(int codec);

/* Bytes per 4-sample block: 4 for aptX and aptX LL, 6 for aptX HD. */
int hb_aptx_frame_bytes(int codec);
/* Nominal coded bitrate at sample_rate (constant, no bitrate control). */
int hb_aptx_kbps(int codec, int sample_rate);
const char *hb_aptx_name(int codec);

/* Effective jitter-buffer floors. aptX is constant-bitrate; classic/HD
 * want a little more room than LL on the same link. */
#define HB_APTX_MIN_QUEUE_MS    80
#define HB_APTX_LL_MIN_QUEUE_MS 40

#endif

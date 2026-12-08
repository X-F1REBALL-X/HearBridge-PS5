/* LDAC (Sony) A2DP codec: capability element, negotiation and the
 * bitrate ladder. Wire format only — the encoder lives in ldac_enc.c.
 *
 * The 12-byte Media Codec capability element is
 *   07 0A 00 FF 2D 01 00 00 AA 00 <freq mask> <channel mask>
 * confirmed against the LDAC dossier (docs/LDAC-PLAN.md) and BlueZ's
 * avdtp_media_codec_capability / a2dp_ldac_t.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef HEARBRIDGE_LDAC_H
#define HEARBRIDGE_LDAC_H

#include <stdint.h>

#define HB_LDAC_VENDOR_ID 0x0000012DU   /* Sony */
#define HB_LDAC_CODEC_ID  0x00AAU

/* AVDTP Media Codec capability element size (category + length + 10). */
#define HB_LDAC_IE_LEN 12

/* Sampling frequency, one-hot. 44.1 kHz is what the codec prefers, but
 * HearBridge captures 48 kHz and has no resampler, so only 48 kHz is
 * offered. */
enum {
    HB_LDAC_FREQ_44100 = 0x20,
    HB_LDAC_FREQ_48000 = 0x10,
    HB_LDAC_FREQ_88200 = 0x08,
    HB_LDAC_FREQ_96000 = 0x04,
    HB_LDAC_FREQ_176400 = 0x02,
    HB_LDAC_FREQ_192000 = 0x01,
};

/* Channel mode, one-hot. Stereo is the only mode that maps onto the
 * capture format; dual channel means two independent stereo streams. */
enum {
    HB_LDAC_MODE_STEREO = 0x01,
    HB_LDAC_MODE_DUAL   = 0x02,
    HB_LDAC_MODE_MONO   = 0x04,
};

/* The sink's advertised options (a mask, not a selection). */
typedef struct {
    int present;
    uint8_t freq_mask;      /* HB_LDAC_FREQ_* bits */
    uint8_t chan_mask;      /* HB_LDAC_MODE_* bits */
} hb_ldac_caps;

/* Find and decode the LDAC element in a service capability list.
 * Returns 1 when found, 0 otherwise. */
int hb_ldac_parse_caps(const uint8_t *caps, int len, hb_ldac_caps *out);

/* Build the 12-byte Media Codec element for SET_CONFIGURATION.
 * cfg[0] = frequency bit, cfg[1] = channel-mode bit. */
int hb_ldac_build_ie(uint8_t out[HB_LDAC_IE_LEN], const uint8_t cfg[2]);

/* Choose 48 kHz stereo from the sink's mask. Returns 1 and fills cfg[2],
 * or 0 and sets *why. Pure. */
int hb_ldac_pick(const hb_ldac_caps *caps, uint8_t cfg[2], const char **why);

/* Quality presets: HQ / SQ / MQ -> target ladder step. */
enum { HB_LDAC_EQMID_HQ = 0, HB_LDAC_EQMID_SQ = 1, HB_LDAC_EQMID_MQ = 2 };

/* The 13-step ladder, highest quality first (990 … 138 kbps), from the
 * driver's bitrate table (docs/LDAC-PLAN.md §3). */
extern const int hb_ldac_kbps[13];
int hb_ldac_eqmid_step(int eqmid);        /* preset -> target step 2..14 */
int hb_ldac_abr_floor_step(int eqmid);    /* preset -> ABR floor step */

/* Step 2..14 -> ladder row 0..12 (990 … 138 kbps). -1 out of range. */
int hb_ldac_step_index(int step);

/* Stereo LDAC at 48 kHz needs a little more jitter room than SBC on the
 * same link. This is an effective floor, not a change to the slider: the
 * page still shows the user's value, the stream uses at least this much. */
#define HB_LDAC_MIN_QUEUE_MS 120

/* Adaptive bitrate controller: same inputs as hb_rate_update(), but it
 * moves the LDAC quality step instead of an SBC bitpool. Starts at the
 * preset's ABR floor and climbs while the link is calm. */
typedef struct {
    int target;         /* preset step (HQ 2 / SQ 3 / MQ 6) */
    int floor;          /* first step (HQ 6 / SQ 9 / MQ 14) */
    int cur;            /* current step 2..14 */
    long t_change;      /* last change */
    long t_calm;        /* start of the current calm window */
    long last_drops;
    int hold_step;      /* forced step while a dip is active */
    long hold_until;
} hb_ldac_abr;

void hb_ldac_abr_init(hb_ldac_abr *a, int eqmid, long now_ms);
/* Call often (every packet). queue = packets waiting, qmax = capacity,
 * drops = total media drops. Returns the step to use. A new drop or a
 * queue over half full moves 2 steps down (higher step number) at most
 * every 300 ms; 4 s calm moves 2 steps back up (lower) toward target. */
int  hb_ldac_abr_update(hb_ldac_abr *a, long now_ms, int queue, int qmax,
                        long drops);
/* A link dip (linktune.h): floor now, no climb until `until`. */
void hb_ldac_abr_hold(hb_ldac_abr *a, long now_ms, long until);

#endif

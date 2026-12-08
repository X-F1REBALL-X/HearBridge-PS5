/* libldac adapter for HearBridge: feed interleaved s16, get complete
 * A2DP LDAC payloads. The encoder is AOSP external/libldac (Apache-2.0),
 * vendored under src/third_party/libldac.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef HEARBRIDGE_LDAC_ENC_H
#define HEARBRIDGE_LDAC_ENC_H

#include <stddef.h>
#include <stdint.h>

typedef struct hb_ldac_enc hb_ldac_enc;

/* peer_mtu = the sink's media L2CAP MTU. libldac needs 679 (2-DH5);
 * callers must fall back to SBC if it is smaller. step = 2..14. */
hb_ldac_enc *hb_ldac_open(int peer_mtu, int step, int sample_rate);
void hb_ldac_close(hb_ldac_enc *e);

/* Encode up to `frames` interleaved s16 frames. Consumes *used frames
 * (a multiple of 128; 0 while it is still buffering). When a complete
 * codec packet is ready it is written to out[] and *frame_num holds the
 * number of 128-sample LDAC frames in it. Returns bytes, 0 if more input
 * is needed, -1 on error. out_max should be >= 768. */
int hb_ldac_encode(hb_ldac_enc *e, const int16_t *pcm, int frames, int *used,
                   uint8_t *out, size_t out_max, int *frame_num);

/* Quality step 2..14 (990 … 138 kbps). Returns 0 or -1. */
int hb_ldac_set_step(hb_ldac_enc *e, int step);
int hb_ldac_current_step(const hb_ldac_enc *e);
int hb_ldac_kbps_now(const hb_ldac_enc *e);

#endif

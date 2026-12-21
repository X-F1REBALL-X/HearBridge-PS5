/* vo-aacenc adapter for HearBridge: feed interleaved s16, get one AAC-LC
 * payload per 1024-sample frame. Optionally wraps each frame in a LATM
 * AudioMuxElement (RFC 3016) for the A2DP/RTP media payload.
 *
 * The encoder is VisualOn vo-aacenc (Apache-2.0), vendored under
 * src/third_party/vo-aacenc. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef HEARBRIDGE_AAC_ENC_H
#define HEARBRIDGE_AAC_ENC_H

#include <stdint.h>

typedef struct hb_aac_enc hb_aac_enc;

/* Shortest media queue for AAC: one 21.3 ms frame per packet and a fixed
 * bit rate per step, so a few packets of slack are needed (like LDAC). */
#define HB_AAC_MIN_QUEUE_MS 120

/* 48 kHz stereo only (the capture format). bitrate is bits/s; latm != 0
 * wraps each frame in a LATM AudioMuxElement, otherwise raw AAC AUs are
 * returned. max_au_bytes > 0 caps every raw AAC frame (the bit reservoir
 * never lets one grow past it), so a frame always fits a media packet;
 * 0 = the AAC maximum. Returns NULL on bad parameters or encoder failure. */
hb_aac_enc *hb_aac_enc_open(int sample_rate, int channels, int bitrate, int latm,
                            int max_au_bytes);
void hb_aac_enc_close(hb_aac_enc *e);

/* Samples per channel in one AAC frame (1024). */
int hb_aac_enc_frame_samples(const hb_aac_enc *e);
int hb_aac_enc_bitrate(const hb_aac_enc *e);

/* Change the bit rate mid-stream (same frame cap). Returns 1 on success;
 * on failure the encoder keeps running at the old rate and 0 is returned. */
int hb_aac_enc_set_bitrate(hb_aac_enc *e, int bitrate);

/* Feed up to `frames` interleaved s16 frames. Consumes *consumed frames (a
 * multiple of 1024; 0 while still buffering a frame). When a full frame has
 * been encoded, writes one payload to out (LATM AudioMuxElement when opened
 * with latm, else the raw AAC AU) and sets *len. Returns 1 = payload
 * written, 0 = consumed but none ready yet, -1 = error. */
int hb_aac_enc_encode(hb_aac_enc *e, const int16_t *pcm, int frames,
                      int *consumed, uint8_t *out, int out_max, int *len);

/* Build the 2-byte AudioSpecificConfig (AAC-LC 48 kHz stereo) into asc.
 * Exposed for the SDP/MPEG-4 config path and the tests. Returns 2. */
int hb_aac_asc_48k_stereo(uint8_t asc[2]);

#endif

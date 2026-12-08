/* libfreeaptx encoder adapter. See aptx_enc.c. */
#ifndef HEARBRIDGE_APTX_ENC_H
#define HEARBRIDGE_APTX_ENC_H

#include <stddef.h>
#include <stdint.h>

typedef struct hb_aptx_enc hb_aptx_enc;

/* AptX / aptX HD / aptX LL at 48 kHz stereo. NULL when the codec or rate
 * is not supported. */
hb_aptx_enc *hb_aptx_open(int codec, int sample_rate);
void hb_aptx_close(hb_aptx_enc *e);

/* Encode whole 4-sample blocks from pcm. Returns encoded bytes (0 when the
 * encoder is still filling its 90-sample latency), sets *used to the
 * number of input frames consumed and *blocks to the number of 4-sample
 * blocks in the output. -1 on error. */
int hb_aptx_encode(hb_aptx_enc *e, const int16_t *pcm, int frames, int *used,
                   uint8_t *out, size_t out_max, int *blocks);

#endif

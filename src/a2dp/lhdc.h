/* LHDC v5 (Savitech) for the A2DP source: capability bytes, configuration
 * choice, and the encoder wrapper. The codec itself is the Apache-2.0 C
 * port under src/third_party/lhdcv5 (see its README).
 *
 * Codec information element on the wire (inside an AVDTP Media Codec
 * capability: 14 octets, H0 = 13 followed by the 13 octets it counts):
 *   [0] LOSC = 13
 *   [1] media type (audio = 0 << 4)
 *   [2] codec type 0xFF (non-A2DP)
 *   [3..6] vendor id 0x0000053A, little endian
 *   [7..8] codec id 0x4C35, little endian
 *   [9] sample rate mask (48 kHz = 0x10)
 *   [10] bit depth (16 = 0x04, 24 = 0x02) | max rate field | min rate field
 *   [11] version (1) | frame length (5 ms = 0x10)
 *   [12] feature bits (low latency = 0x40, ...)
 *   [13] lossless raw 48 kHz flag (0 = not used)
 */
#ifndef HEARBRIDGE_LHDC_H
#define HEARBRIDGE_LHDC_H

#include <stdint.h>

/* Full codec information element on the wire: H0 (LOSC) + 13 bytes
 * (media type, codec type, vendor/codec id, P6..P10). AOSP's codec_info
 * array is 13 and AVDTP sends codec_info[0] + 1 bytes, so the element is 14
 * bytes even though H0 itself is 13. */
#define LHDC_CIE_LEN 14
#define LHDC_CIE_LOSC_VAL 13   /* H0: bytes after H0 */
#define LHDC_VENDOR_ID 0x0000053AU
#define LHDC_CODEC_ID 0x4C35U
/* Media payload header (2 bytes, after RTP): [frames << 2][sequence].
 * AOSP packs buf_seq and written_frame << 2 into BT_HDR.layer_specific and
 * its LHDC header builder copies that 16-bit value little endian. */
#define LHDC_MEDIA_HEADER 2
#define LHDC_HDR_FRAMES_MAX 63   /* 6 bits above the two reserved bits */
#define LHDC_RTP_HEADER 12
#define LHDC_PACKET_OVERHEAD (LHDC_RTP_HEADER + LHDC_MEDIA_HEADER)

/* Codec information element offsets. */
#define LHDC_CIE_H0 0
#define LHDC_CIE_MEDIA 1
#define LHDC_CIE_CODEC 2
#define LHDC_CIE_VENDOR 3
#define LHDC_CIE_CODEC_ID 7
#define LHDC_CIE_RATE 9
#define LHDC_CIE_FMT 10
#define LHDC_CIE_VER 11
#define LHDC_CIE_FEAT 12
#define LHDC_CIE_P10 13

/* Sample rate bits. */
#define LHDC_RATE_44100 0x20
#define LHDC_RATE_48000 0x10
#define LHDC_RATE_96000 0x04
#define LHDC_RATE_192000 0x01
/* Bit depth bits. */
#define LHDC_FMT_16 0x04
#define LHDC_FMT_24 0x02
#define LHDC_FMT_32 0x01
/* Max target bitrate, bits 5:4 of the format octet. */
#define LHDC_MAX_MASK 0x30
#define LHDC_MAX_1000 0x00
#define LHDC_MAX_400 0x10
#define LHDC_MAX_500 0x20
#define LHDC_MAX_900 0x30
/* Min target bitrate, bits 7:6. */
#define LHDC_MIN_MASK 0xC0
#define LHDC_MIN_64 0x00
#define LHDC_MIN_160 0x40
#define LHDC_MIN_256 0x80
#define LHDC_MIN_400 0xC0
/* Version / frame length. */
#define LHDC_VER_MASK 0x0F
#define LHDC_VER_1 0x01
#define LHDC_FRAME_LEN_5MS 0x10
/* Features. */
#define LHDC_FEAT_LL 0x40

/* The encoder supports these bitrate indexes (kbps at 44.1/48 kHz). */
#define LHDC_Q_LOW0 0   /* 64  */
#define LHDC_Q_LOW1 1   /* 160 */
#define LHDC_Q_LOW2 2   /* 192 */
#define LHDC_Q_LOW3 3   /* 240/256 */
#define LHDC_Q_LOW4 4   /* 320 */
#define LHDC_Q_LOW 5    /* 400 */
#define LHDC_Q_MID 6    /* 480/500 */
#define LHDC_Q_HIGH 7   /* 900 */
#define LHDC_Q_HIGH1 8  /* 1000 */
#define LHDC_Q_MAX 8

typedef struct {
    uint8_t cfg[LHDC_CIE_LEN]; /* the IE to send in SetConfiguration */
    int sample_rate;           /* 48000 (the capture rate) */
    int bits;                  /* 16 or 24 */
    int max_kbps;              /* sink's advertised ceiling */
    int min_kbps;              /* sink's advertised floor */
    int quality;               /* starting LHDC_Q_* index */
    int quality_min, quality_max;
    int ll;                    /* sink advertised low latency */
} lhdc_config;

/* Parse a 13-octet LHDC codec information element (starting at LOSC).
 * Returns 1 when it is LHDC v5, 48 kHz, 16/24-bit, 5 ms; 0 and *why
 * otherwise. Pure. */
int lhdc_parse_cie(const uint8_t *cie, int len, lhdc_config *out, const char **why);

/* Build the configuration we would send from the sink's capability IE.
 * Prefers 16-bit PCM (what Avcap2 gives us) and a 900 kbps start when the
 * sink allows it, clamped into its min/max. Returns 1 or 0 with *why. */
int lhdc_build_config(const uint8_t *caps, int len, lhdc_config *out, const char **why);

/* Encoded-frame packetizer. */
typedef struct lhdc_enc lhdc_enc;

/* media_payload_max is the room for LHDC frames in one media packet: the
 * peer media MTU minus the RTP and 2-byte LHDC headers. Returns NULL when
 * the config is unsupported or the MTU is too small. */
lhdc_enc *lhdc_enc_open(const lhdc_config *cfg, int media_payload_max);
void lhdc_enc_close(lhdc_enc *e);

/* Feed interleaved s16 stereo. Consumes up to *consumed frames (which may
 * be less than `frames` when the internal 5 ms block fills). When a whole
 * media payload is ready, writes it to out and sets *len / *frames.
 * Returns 1 = payload written, 0 = consumed but no payload yet, -1 = error. */
int lhdc_enc_feed(lhdc_enc *e, const int16_t *pcm, int frames, int *consumed,
                  uint8_t *out, int out_max, int *len, int *frames_out);

/* Samples per channel in one 5 ms frame (240 at 48 kHz). */
int lhdc_enc_block(const lhdc_enc *e);
/* Current / allowed bitrate indexes. */
int lhdc_enc_quality(const lhdc_enc *e);
int lhdc_enc_set_quality(lhdc_enc *e, int quality);
int lhdc_enc_quality_min(const lhdc_enc *e);
int lhdc_enc_quality_max(const lhdc_enc *e);
int lhdc_enc_kbps(const lhdc_enc *e);
/* kbps for a quality index at 48 kHz (for logs / status). */
int lhdc_quality_kbps(int quality);

#endif

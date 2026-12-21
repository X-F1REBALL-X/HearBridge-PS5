/* Developed by X-F1REBALL-X. Writes AAC streams for a real decoder (ffmpeg)
 * to check: a reference PCM file, the raw AAC frames wrapped in ADTS, and
 * the LATM AudioMuxElements exactly as sent over A2DP (capped for a
 * 672-byte MTU) wrapped in LOAS sync headers. tests/aac_snr.py compares
 * the decoded audio with the reference.
 *   test_aac_dec ref.s16 out.adts out.loas */
#include "aac_enc.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>

#define FRAMES 300                 /* 300 x 1024 samples = 6.4 s */
#define TWO_PI 6.283185307179586

static void adts_header(uint8_t h[7], int au_len)
{
    int fl = au_len + 7;
    h[0] = 0xFF;
    h[1] = 0xF1;                   /* MPEG-4, layer 0, no CRC */
    h[2] = (uint8_t)((1 << 6) | (3 << 2));    /* LC, 48 kHz, chan cfg hi bit 0 */
    h[3] = (uint8_t)((2 << 6) | ((fl >> 11) & 3));   /* stereo */
    h[4] = (uint8_t)((fl >> 3) & 0xFF);
    h[5] = (uint8_t)(((fl & 7) << 5) | 0x1F);
    h[6] = 0xFC;
}

int main(int argc, char **argv)
{
    FILE *fr, *fa, *fl;
    hb_aac_enc *raw, *latm;
    int16_t pcm[1024 * 2];
    uint8_t out[2048];
    long t = 0;
    int f, i, n_raw = 0, n_latm = 0, maxl = 0;

    if (argc < 4) { fprintf(stderr, "usage: %s ref.s16 out.adts out.loas\n", argv[0]); return 2; }
    fr = fopen(argv[1], "wb"); fa = fopen(argv[2], "wb"); fl = fopen(argv[3], "wb");
    raw = hb_aac_enc_open(48000, 2, 256000, 0, 0);           /* uncapped, raw AUs */
    latm = hb_aac_enc_open(48000, 2, 231000, 1, 650);        /* what a 672 MTU gets */
    if (!fr || !fa || !fl || !raw || !latm) { fprintf(stderr, "setup failed\n"); return 2; }

    for (f = 0; f < FRAMES; f++) {
        int used, len;
        for (i = 0; i < 1024; i++, t++) {
            double s = t / 48000.0;
            /* left: linear chirp 200 Hz -> 6 kHz over the clip (one clear
             * delay for the alignment), right: 1 kHz tone */
            double T = FRAMES * 1024 / 48000.0;
            pcm[i * 2]     = (int16_t)(8000 * sin(TWO_PI * (200 * s + (6000 - 200) * s * s / (2 * T))));
            pcm[i * 2 + 1] = (int16_t)(9000 * sin(TWO_PI * 1000 * s));
        }
        fwrite(pcm, sizeof pcm, 1, fr);
        if (hb_aac_enc_encode(raw, pcm, 1024, &used, out, (int)sizeof out, &len) == 1) {
            uint8_t h[7];
            adts_header(h, len);
            fwrite(h, 7, 1, fa);
            fwrite(out, (size_t)len, 1, fa);
            n_raw++;
        }
        if (hb_aac_enc_encode(latm, pcm, 1024, &used, out, (int)sizeof out, &len) == 1) {
            uint8_t h[3];                          /* LOAS: 0x2B7 sync + 13-bit length */
            h[0] = 0x56;
            h[1] = (uint8_t)(0xE0 | ((len >> 8) & 0x1F));
            h[2] = (uint8_t)(len & 0xFF);
            fwrite(h, 3, 1, fl);
            fwrite(out, (size_t)len, 1, fl);
            if (len + 12 > maxl) maxl = len + 12;
            n_latm++;
        }
    }
    fclose(fr); fclose(fa); fclose(fl);
    hb_aac_enc_close(raw);
    hb_aac_enc_close(latm);
    printf("aac-dec: %d raw frames, %d LATM frames, largest A2DP packet %d B (MTU 672)\n",
           n_raw, n_latm, maxl);
    return (n_raw > FRAMES - 4 && n_latm > FRAMES - 4 && maxl <= 672) ? 0 : 1;
}

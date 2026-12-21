/* Developed by X-F1REBALL-X. A2DP AAC: capability parse/select, the
 * SET_CONFIGURATION element, LATM AudioMuxElement framing, and encoding
 * 48 kHz stereo PCM into valid AAC frames (vo-aacenc). */
#include "aac.h"
#include "aac_enc.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int fails;
#define CHECK(c, m) do { if (c) printf("ok   %s\n", m); else { printf("FAIL %s\n", m); fails++; } } while (0)

/* ---- MSB-first bit reader, mirror of the LATM writer ------------------- */
typedef struct { const uint8_t *p; int nbits; int pos; } bitr;
static uint32_t rd(bitr *b, int n)
{
    uint32_t v = 0;
    while (n--) {
        int byte = b->pos >> 3, bit = 7 - (b->pos & 7);
        v = (v << 1) | (b->pos < b->nbits ? ((b->p[byte] >> bit) & 1u) : 0u);
        b->pos++;
    }
    return v;
}

/* Parse a LATM AudioMuxElement (muxConfigPresent, useSameStreamMux=0).
 * Returns the embedded AU length, or -1 on a structural mismatch. Fills
 * asc_out[2]. */
static int latm_parse(const uint8_t *buf, int len, uint8_t asc_out[2])
{
    bitr b = { buf, len * 8, 0 };
    int au = 0;
    if (rd(&b, 1) != 0) return -1;          /* useSameStreamMux = 0 */
    if (rd(&b, 1) != 0) return -1;          /* audioMuxVersion = 0 */
    if (rd(&b, 1) != 1) return -1;          /* allStreamsSameTimeFraming */
    if (rd(&b, 6) != 0) return -1;          /* numSubFrames */
    if (rd(&b, 4) != 0) return -1;          /* numProgram */
    if (rd(&b, 3) != 0) return -1;          /* numLayer */
    asc_out[0] = (uint8_t)rd(&b, 8);
    asc_out[1] = (uint8_t)rd(&b, 8);
    if (rd(&b, 3) != 0) return -1;          /* frameLengthType = 0 */
    if (rd(&b, 8) != 0xFF) return -1;       /* latmBufferFullness */
    if (rd(&b, 1) != 0) return -1;          /* otherDataPresent */
    if (rd(&b, 1) != 0) return -1;          /* crcCheckPresent */
    for (;;) {                              /* PayloadLengthInfo */
        uint32_t v = rd(&b, 8);
        au += (int)v;
        if (v != 255) break;
    }
    return au;
}

int main(void)
{
    const char *why;
    hb_aac_caps caps;
    hb_aac_config cfg;
    uint8_t asc[2];

    /* 1. Parse an AAC Media Codec element out of a caps list (SBC first). */
    {
        static const uint8_t list[] = {
            0x07, 0x02, 0x00, 0x00,                     /* a short non-AAC codec elem */
            0x07, 0x08, 0x00, 0x02, 0xC0, 0x01, 0x84, 0x83, 0xE8, 0x00
        };
        /* object C0 = MPEG-2+4 LC; freq 0x11<<... here octet3=0x01 octet4=0x14:
         * freq = (0x01<<4)|(0x84>>4) = 0x18 (44100|48000); chan = 0x84&0x0C = 0x04;
         * bitrate = 0x03E800 = 256000, VBR set. */
        CHECK(hb_aac_parse_caps(list, sizeof list, &caps), "parse: AAC element found past a non-AAC one");
        CHECK(caps.obj_mask == 0xC0, "parse: object mask MPEG-2+4 LC");
        CHECK(caps.freq_mask == (HB_AAC_FREQ_44100 | HB_AAC_FREQ_48000), "parse: 44.1 + 48 kHz");
        CHECK(caps.chan_mask == HB_AAC_CHAN_2, "parse: stereo");
        CHECK(caps.vbr == 1 && caps.max_bitrate == 256000, "parse: VBR, 256 kbps ceiling");
    }

    /* 2. Pick 48 kHz stereo AAC-LC and check the element bytes. */
    {
        static const uint8_t want_ie[HB_AAC_IE_LEN] =
            { 0x07, 0x08, 0x00, 0x02, 0x40, 0x00, 0x84, 0x03, 0xE8, 0x00 };
        memset(&caps, 0, sizeof caps);
        caps.present = 1;
        caps.obj_mask = HB_AAC_OT_MPEG4_LC | HB_AAC_OT_MPEG2_LC;
        caps.freq_mask = HB_AAC_FREQ_48000 | HB_AAC_FREQ_44100;
        caps.chan_mask = HB_AAC_CHAN_2 | HB_AAC_CHAN_1;
        caps.vbr = 1;
        caps.max_bitrate = 320000;
        CHECK(hb_aac_pick(&caps, 256000, &cfg, &why), "pick: 48k stereo AAC-LC");
        CHECK(cfg.obj == HB_AAC_OT_MPEG4_LC && cfg.freq == HB_AAC_FREQ_48000 &&
              cfg.chan == HB_AAC_CHAN_2 && cfg.bitrate == 256000 && cfg.vbr == 0,
              "pick: MPEG-4 LC, 48k, stereo, 256 kbps, CBR even if the sink allows VBR");
        CHECK(memcmp(cfg.ie, want_ie, HB_AAC_IE_LEN) == 0, "pick: SET_CONFIGURATION element bytes");
    }

    /* 3. Target clamped to the sink ceiling. */
    CHECK(hb_aac_pick(&caps, 400000, &cfg, &why) && cfg.bitrate == 320000,
          "pick: target clamped to the sink's 320 kbps ceiling");

    /* 4. Negatives. */
    {
        hb_aac_caps c = caps;
        c.freq_mask = HB_AAC_FREQ_44100;
        CHECK(!hb_aac_pick(&c, 256000, &cfg, &why), "pick: no 48 kHz -> refused");
        c = caps; c.chan_mask = HB_AAC_CHAN_1;
        CHECK(!hb_aac_pick(&c, 256000, &cfg, &why), "pick: no stereo -> refused");
        c = caps; c.obj_mask = HB_AAC_OT_MPEG4_LTP;
        CHECK(!hb_aac_pick(&c, 256000, &cfg, &why), "pick: no AAC-LC -> refused");
    }

    /* 5. AudioSpecificConfig for AAC-LC 48k stereo. */
    hb_aac_asc_48k_stereo(asc);
    CHECK(asc[0] == 0x11 && asc[1] == 0x90, "asc: AAC-LC 48 kHz stereo = 11 90");

    /* 6. Round-trip: build an element, parse it back. */
    {
        hb_aac_config c2;
        hb_aac_caps back;
        memset(&c2, 0, sizeof c2);
        c2.obj = HB_AAC_OT_MPEG4_LC; c2.freq = HB_AAC_FREQ_48000;
        c2.chan = HB_AAC_CHAN_2; c2.vbr = 0; c2.bitrate = 264000;
        hb_aac_build_ie(&c2, c2.ie);
        CHECK(hb_aac_parse_caps(c2.ie, HB_AAC_IE_LEN, &back) &&
              (back.obj_mask & HB_AAC_OT_MPEG4_LC) && (back.freq_mask & HB_AAC_FREQ_48000) &&
              (back.chan_mask & HB_AAC_CHAN_2) && back.vbr == 0 && back.max_bitrate == 264000,
              "build/parse round-trip");
    }

    /* 7. Encode 48 kHz stereo PCM -> LATM AudioMuxElements. */
    {
        hb_aac_enc *e = hb_aac_enc_open(48000, 2, 256000, 1, 0);
        int frames_out = 0, f, good_latm = 0, last_len = 0;
        int16_t pcm[1024 * 2];
        CHECK(e != NULL, "enc: open 48k stereo 256 kbps LATM");
        CHECK(hb_aac_enc_frame_samples(e) == 1024, "enc: 1024 samples per frame");
        for (f = 0; e && f < 40; f++) {
            int i, used = 0, len = 0;
            uint8_t out[2048], pasc[2];
            int au;
            for (i = 0; i < 1024; i++) {
                int16_t s = (int16_t)((i % 64 < 32) ? 6000 : -6000);
                pcm[i * 2] = s; pcm[i * 2 + 1] = s;
            }
            if (hb_aac_enc_encode(e, pcm, 1024, &used, out, (int)sizeof out, &len) == 1) {
                frames_out++;
                last_len = len;
                au = latm_parse(out, len, pasc);
                if (au > 0 && au <= len && pasc[0] == 0x11 && pasc[1] == 0x90) good_latm++;
            }
        }
        CHECK(frames_out > 0, "enc: produced AAC frames");
        CHECK(good_latm > 0, "enc: LATM frames parse back with the right ASC and AU length");
        CHECK(last_len > 100 && last_len < 1024, "enc: ~256 kbps frame size is plausible");
        hb_aac_enc_close(e);
    }

    /* 8. Raw-AU mode (no LATM). */
    {
        hb_aac_enc *e = hb_aac_enc_open(48000, 2, 256000, 0, 0);
        int f, got = 0, used, len;
        int16_t pcm[1024 * 2];
        uint8_t out[2048];
        memset(pcm, 0, sizeof pcm);
        for (f = 0; e && f < 8; f++)
            if (hb_aac_enc_encode(e, pcm, 1024, &used, out, (int)sizeof out, &len) == 1 && len > 0)
                got = 1;
        CHECK(e && got, "enc: raw-AU mode returns AAC frames");
        hb_aac_enc_close(e);
    }

    /* 9. A 672-byte media MTU: frames capped at 650 bytes never exceed it,
     *    even on transients that drain the bit reservoir (measured before
     *    the cap: 764-byte peaks at ~207 kbps). */
    {
        hb_aac_enc *e = hb_aac_enc_open(48000, 2, 219000, 0, 648);
        int f, i, used, len, n = 0, over = 0, maxl = 0;
        int16_t pcm[1024 * 2];
        uint8_t out[2048];
        unsigned r = 12345;
        for (f = 0; e && f < 1500; f++) {
            for (i = 0; i < 2048; i++) {
                int v;
                r = r * 1103515245u + 12345u;
                v = (int)((r >> 16) & 0x7fff) - 16384;
                pcm[i] = (int16_t)((f % 50) < 5 ? v * 2 : v / 8 + (((i / 3) % 40) < 20 ? 3000 : -3000));
            }
            if (hb_aac_enc_encode(e, pcm, 1024, &used, out, (int)sizeof out, &len) == 1) {
                n++;
                if (len > maxl) maxl = len;
                if (len > 648) over++;
            }
        }
        printf("     (capped 648 B: %d frames, largest %d B)\n", n, maxl);
        CHECK(e && n > 1000 && over == 0, "enc: frame cap holds on transients (fits a 672-byte MTU)");
        hb_aac_enc_close(e);
    }

    printf(fails ? "FAILED (%d)\n" : "ALL OK (0 failures)\n", fails);
    return fails != 0;
}

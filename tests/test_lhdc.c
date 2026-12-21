/* LHDC v5: capability parse/build, encoder bitstream, media header.
 * The encoder hash is from the AOSP Rust reference (android-17.0.0_r1)
 * for the same PCM and settings; see src/third_party/lhdcv5/README. */
#include "lhdc.h"
#include "avdtp.h"
#include "hsprefs.h"

#include <stdio.h>
#include <stdint.h>
#include <string.h>

static int fails;
#define CHECK(c, m) do { if (!(c)) { printf("FAIL %s\n", m); fails++; } \
                         else printf("ok   %s\n", m); } while (0)

static uint8_t SINK_CAPS[LHDC_CIE_LEN] = {
    LHDC_CIE_LOSC_VAL, 0x00, 0xFF,
    0x3A, 0x05, 0x00, 0x00,      /* vendor 0x0000053A, LE */
    0x35, 0x4C,                  /* codec 0x4C35, LE */
    LHDC_RATE_44100 | LHDC_RATE_48000,
    LHDC_FMT_16 | LHDC_FMT_24 | LHDC_MAX_900 | LHDC_MIN_160,
    LHDC_VER_1 | LHDC_FRAME_LEN_5MS,
    LHDC_FEAT_LL,
    0,                              /* P10: lossless raw off */
};

static uint32_t lcg = 1;
static uint64_t fnv = 1469598103934665603ULL;

static void fold(const uint8_t *p, int n)
{
    int i;
    for (i = 0; i < n; i++) {
        fnv ^= p[i];
        fnv *= 1099511628211ULL;
    }
}

static void fold32(uint32_t v)
{
    uint8_t b[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
    fold(b, 4);
}

static void caps_tests(void)
{
    lhdc_config c;
    const char *why = NULL;
    uint8_t bad[LHDC_CIE_LEN];

    CHECK(lhdc_parse_cie(SINK_CAPS, LHDC_CIE_LEN, &c, &why), "caps: LHDC v5 parsed");
    CHECK(c.sample_rate == 48000 && c.bits == 16, "caps: 48 kHz / 16-bit chosen");
    CHECK(c.max_kbps == 900 && c.min_kbps == 160, "caps: bitrate 160-900");
    CHECK(c.quality == LHDC_Q_LOW3, "caps: start at 256 kbps");
    CHECK(c.quality_min == LHDC_Q_LOW1 && c.quality_max == LHDC_Q_HIGH,
          "caps: quality ladder 160-900");
    CHECK(c.ll, "caps: low-latency advertised");

    CHECK(lhdc_build_config(SINK_CAPS, LHDC_CIE_LEN, &c, &why), "config: built");
    CHECK(c.cfg[LHDC_CIE_H0] == LHDC_CIE_LOSC_VAL && c.cfg[LHDC_CIE_CODEC] == 0xFF,
          "config: LOSC 13 and vendor codec type");
    CHECK(c.cfg[LHDC_CIE_VENDOR] == 0x3A && c.cfg[LHDC_CIE_CODEC_ID] == 0x35,
          "config: Savitech vendor/codec id");
    CHECK(c.cfg[LHDC_CIE_RATE] == LHDC_RATE_48000, "config: 48 kHz only");
    CHECK(c.cfg[LHDC_CIE_FMT] == (LHDC_FMT_16 | LHDC_MAX_900 | LHDC_MIN_160),
          "config: 16-bit with the sink range");
    CHECK(c.cfg[LHDC_CIE_VER] == (LHDC_VER_1 | LHDC_FRAME_LEN_5MS),
          "config: v5, 5 ms frames");
    CHECK(c.cfg[LHDC_CIE_FEAT] == 0, "config: no optional features");
    {
        static const uint8_t want[LHDC_CIE_LEN] = {
            13, 0x00, 0xFF, 0x3A, 0x05, 0x00, 0x00, 0x35, 0x4C,
            0x10, 0x74, 0x11, 0x00, 0x00
        };
        CHECK(!memcmp(c.cfg, want, sizeof want), "config: exact AOSP wire bytes");
    }

    memcpy(bad, SINK_CAPS, sizeof bad);
    bad[LHDC_CIE_RATE] = LHDC_RATE_44100;
    CHECK(!lhdc_parse_cie(bad, LHDC_CIE_LEN, &c, &why), "reject: 44.1 kHz only");

    memcpy(bad, SINK_CAPS, sizeof bad);
    bad[LHDC_CIE_VENDOR] = 0x3B;
    CHECK(!lhdc_parse_cie(bad, LHDC_CIE_LEN, &c, &why), "reject: wrong vendor");

    memcpy(bad, SINK_CAPS, sizeof bad);
    bad[LHDC_CIE_VER] = LHDC_FRAME_LEN_5MS;          /* version 0 */
    CHECK(!lhdc_parse_cie(bad, LHDC_CIE_LEN, &c, &why), "reject: no v5 subversion");

    memcpy(bad, SINK_CAPS, sizeof bad);
    bad[LHDC_CIE_VER] = LHDC_VER_1;                  /* no 5 ms frame bit */
    CHECK(!lhdc_parse_cie(bad, LHDC_CIE_LEN, &c, &why), "reject: no 5 ms frames");

    memcpy(bad, SINK_CAPS, sizeof bad);
    bad[LHDC_CIE_FMT] &= (uint8_t)~0x07;             /* no PCM depth */
    CHECK(!lhdc_parse_cie(bad, LHDC_CIE_LEN, &c, &why), "reject: no 16/24-bit PCM");
}

static void avdtp_caps_test(void)
{
    uint8_t caps[2 + 2 + 6 + 2 + LHDC_CIE_LEN + 2];
    uint8_t only_lhdc[2 + LHDC_CIE_LEN];
    uint8_t bad_lhdc[2 + LHDC_CIE_LEN];
    avdtp_sink_info si;
    int n = 0;

    /* Media Transport, SBC, LHDC, Delay Reporting: exactly what a headset
     * sends as the answer to GetCapabilities. */
    caps[n++] = 0x01; caps[n++] = 0x00;
    caps[n++] = 0x07; caps[n++] = 0x06;
    caps[n++] = 0x00; caps[n++] = 0x00;         /* audio, SBC */
    caps[n++] = 0x13; caps[n++] = 0xFF;         /* 48 kHz, stereo/joint */
    caps[n++] = 0x02; caps[n++] = 0x35;         /* bitpool 2-53 */
    caps[n++] = 0x07;                           /* category, then H0..P10 */
    memcpy(caps + n, SINK_CAPS, LHDC_CIE_LEN); n += LHDC_CIE_LEN;
    caps[n++] = 0x08; caps[n++] = 0x00;         /* delay reporting */

    memset(&si, 0, sizeof si);
    CHECK(avdtp_parse_codec_caps(caps, n, &si), "avdtp: SBC + LHDC capabilities parsed");
    CHECK(si.have_sbc && si.bitpool_min == 2 && si.bitpool_max == 0x35,
          "avdtp: SBC bitpool range");
    CHECK(si.have_lhdc && si.lhdc_caps[LHDC_CIE_RATE] ==
              (LHDC_RATE_44100 | LHDC_RATE_48000), "avdtp: LHDC raw element kept");
    CHECK(si.delay_report, "avdtp: delay reporting capability");

    only_lhdc[0] = 0x07;
    memcpy(only_lhdc + 1, SINK_CAPS, LHDC_CIE_LEN);
    memset(&si, 0, sizeof si);
    CHECK(avdtp_parse_codec_caps(only_lhdc, (int)sizeof only_lhdc, &si) &&
              si.have_lhdc && !si.have_sbc, "avdtp: LHDC-only SEP");

    bad_lhdc[0] = 0x07;
    memcpy(bad_lhdc + 1, SINK_CAPS, LHDC_CIE_LEN);
    bad_lhdc[1 + LHDC_CIE_RATE] = LHDC_RATE_44100;   /* no 48 kHz */
    memset(&si, 0, sizeof si);
    CHECK(!avdtp_parse_codec_caps(bad_lhdc, (int)sizeof bad_lhdc, &si) && !si.have_lhdc,
          "avdtp: 44.1-only LHDC is not usable");
}

static void encoder_test(void)
{
    lhdc_config c;
    lhdc_enc *e;
    int16_t pcm[240 * 2];
    uint8_t out[8192];
    int f, packets = 0, frames = 0, bytes = 0;

    CHECK(lhdc_parse_cie(SINK_CAPS, LHDC_CIE_LEN, &c, NULL), "enc: config");
    c.quality = LHDC_Q_HIGH;             /* keep the q7 golden vector */
    e = lhdc_enc_open(&c, 646);
    CHECK(e != NULL, "enc: open 48 kHz / 900 kbps / 646-byte payload");
    if (!e) return;
    CHECK(lhdc_enc_block(e) == 240, "enc: 240 samples per 5 ms frame");
    CHECK(lhdc_enc_kbps(e) == 900, "enc: 900 kbps");

    for (f = 0; f < 400; f++) {
        int i, off = 0, consumed, len, nf, r;
        for (i = 0; i < 240 * 2; i++) {
            lcg = lcg * 1664525u + 1013904223u;
            pcm[i] = (int16_t)(lcg >> 16);
        }
        do {
            len = nf = 0;
            r = lhdc_enc_feed(e, pcm + off * 2, 240 - off, &consumed, out, (int)sizeof out,
                              &len, &nf);
            if (r < 0) {
                CHECK(0, "enc: feed");
                lhdc_enc_close(e);
                return;
            }
            off += consumed;
            if (r > 0) {
                fold(out, len);
                fold32((uint32_t)len);
                fold32((uint32_t)nf);
                bytes += len;
                packets++;
                frames += nf;
                if (len > 646 || nf <= 0) CHECK(0, "enc: packet fits the payload budget");
            }
        } while (off < 240 && consumed > 0);
    }
    CHECK(packets == 400 && frames == 400 && bytes == 225600, "enc: 400 packets, 400 frames");
    CHECK(fnv == 0x72AFDD25A8377DF3ULL, "enc: bit-exact with the AOSP Rust reference");

    CHECK(lhdc_enc_set_quality(e, LHDC_Q_LOW) && lhdc_enc_kbps(e) == 400,
          "enc: switch to 400 kbps");
    CHECK(lhdc_enc_set_quality(e, 99) && lhdc_enc_quality(e) == LHDC_Q_HIGH,
          "enc: a bad quality clamps to the sink maximum");
    lhdc_enc_close(e);

    /* A small media MTU cannot carry a 900/1000 kbps frame. The ceiling
     * drops to what fits, so ABR never asks for an oversized frame. */
    e = lhdc_enc_open(&c, 300);
    CHECK(e != NULL && lhdc_enc_kbps(e) == 400 && lhdc_enc_quality_max(e) == LHDC_Q_LOW,
          "enc: 300-byte payload caps the ladder at 400 kbps");
    lhdc_enc_close(e);
    CHECK(lhdc_enc_open(&c, 240) == NULL, "enc: below the LHDC MTU floor -> refused");
}

static void media_test(void)
{
    avdtp_session s;
    uint8_t payload[100], pkt[256];
    int n;

    memset(&s, 0, sizeof s);
    s.codec.codec = HB_CODEC_LHDC;
    s.rtp_seq = 1;
    s.rtp_ts = 0;
    s.rtp_ssrc = 0x48524247;
    memset(payload, 0xA5, sizeof payload);
    n = avdtp_build_media(&s, payload, (int)sizeof payload, 480, 2, pkt, (int)sizeof pkt);
    CHECK(n == 14 + (int)sizeof payload, "media: RTP + 2-byte LHDC header + payload");
    CHECK(pkt[12] == (2 << 2) && pkt[13] == 0, "media: header [frames << 2][seq]");
    CHECK(pkt[14] == 0xA5 && pkt[13 + sizeof payload] == 0xA5, "media: payload after header");
    CHECK(s.rtp_seq == 2 && s.rtp_ts == 480, "media: RTP seq/timestamp advanced");

    n = avdtp_build_media(&s, payload, (int)sizeof payload, 960, 60, pkt, (int)sizeof pkt);
    CHECK(n > 0 && pkt[12] == 0xF0 && pkt[13] == 1,
          "media: 60 frames, next sequence -> 0xF0 0x01");
    CHECK(avdtp_build_media(&s, payload, (int)sizeof payload, 960, 64, pkt, (int)sizeof pkt) == 0,
          "media: 64 frames do not fit the 6-bit count");
}

int main(void)
{
    caps_tests();
    avdtp_caps_test();
    encoder_test();
    media_test();
    if (fails) {
        printf("FAILED: %d\n", fails);
        return 1;
    }
    printf("all LHDC v5 tests passed\n");
    return 0;
}

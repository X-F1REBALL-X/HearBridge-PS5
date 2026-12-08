/* Host test for the LDAC wire helpers: capability element, negotiation,
 * ladder, and the A2DP media packet it feeds. No encoder needed. */
#include "avdtp.h"
#include "ldac.h"

#include <stdio.h>
#include <string.h>

static int failures;

#define CHECK(cond, ...) do { \
    if (!(cond)) { \
        printf("FAIL %s:%d: ", __FILE__, __LINE__); \
        printf(__VA_ARGS__); \
        printf("\n"); \
        failures++; \
    } \
} while (0)

static void test_ie(void)
{
    static const uint8_t want[12] = {
        0x07, 0x0A, 0x00, 0xFF, 0x2D, 0x01, 0x00, 0x00, 0xAA, 0x00, 0x10, 0x01
    };
    uint8_t cfg[2] = { HB_LDAC_FREQ_48000, HB_LDAC_MODE_STEREO };
    uint8_t ie[HB_LDAC_IE_LEN];
    int n = hb_ldac_build_ie(ie, cfg);

    CHECK(n == 12, "element length %d", n);
    CHECK(!memcmp(ie, want, sizeof want), "element bytes differ");
    if (memcmp(ie, want, sizeof want)) {
        int i;
        printf("  got:");
        for (i = 0; i < 12; i++) printf(" %02x", ie[i]);
        printf("\n  want:");
        for (i = 0; i < 12; i++) printf(" %02x", want[i]);
        printf("\n");
    }
}

static void test_parse(void)
{
    /* Media Transport + Delay Reporting + LDAC, all frequencies and all
     * three channel modes. */
    static const uint8_t caps[] = {
        0x01, 0x00,
        0x07, 0x0A, 0x00, 0xFF, 0x2D, 0x01, 0x00, 0x00, 0xAA, 0x00, 0x3F, 0x07,
        0x08, 0x00
    };
    hb_ldac_caps c;
    uint8_t cfg[2];
    const char *why = NULL;

    CHECK(hb_ldac_parse_caps(caps, (int)sizeof caps, &c) == 1, "LDAC not found");
    CHECK(c.present && c.freq_mask == 0x3F && c.chan_mask == 0x07,
          "masks %02x %02x", c.freq_mask, c.chan_mask);
    CHECK(hb_ldac_pick(&c, cfg, &why) == 1 && cfg[0] == 0x10 && cfg[1] == 0x01,
          "pick failed: %s", why ? why : "?");

    /* Wrong vendor / codec id / truncated element. */
    {
        uint8_t bad[sizeof caps];
        memcpy(bad, caps, sizeof bad);
        bad[4] = 0x2E;
        CHECK(hb_ldac_parse_caps(bad, (int)sizeof bad, &c) == 0, "accepted vendor 0x2E");
        memcpy(bad, caps, sizeof bad);
        bad[10] = 0xAB;
        CHECK(hb_ldac_parse_caps(bad, (int)sizeof bad, &c) == 0, "accepted codec 0xAB");
        CHECK(hb_ldac_parse_caps(caps, 4, &c) == 0, "accepted truncated caps");
    }
}

static void test_pick(void)
{
    hb_ldac_caps c;
    uint8_t cfg[2];
    const char *why = NULL;

    memset(&c, 0, sizeof c);
    c.present = 1;
    c.freq_mask = HB_LDAC_FREQ_44100;
    c.chan_mask = HB_LDAC_MODE_STEREO;
    CHECK(hb_ldac_pick(&c, cfg, &why) == 0 && why, "44.1 kHz-only accepted");

    c.freq_mask = HB_LDAC_FREQ_48000;
    c.chan_mask = HB_LDAC_MODE_DUAL | HB_LDAC_MODE_MONO;
    CHECK(hb_ldac_pick(&c, cfg, &why) == 0 && why, "dual/mono-only accepted");

    c.chan_mask = HB_LDAC_MODE_STEREO;
    CHECK(hb_ldac_pick(&c, cfg, &why) == 1, "48 kHz stereo rejected: %s",
          why ? why : "?");
    CHECK(cfg[0] == 0x10 && cfg[1] == 0x01, "wrong selection %02x %02x",
          cfg[0], cfg[1]);

    c.present = 0;
    CHECK(hb_ldac_pick(&c, cfg, &why) == 0 && why, "absent codec accepted");
}

static void test_ladder(void)
{
    static const int want[13] = {
        990, 660, 492, 396, 330, 282, 246, 216, 198, 180, 162, 150, 138
    };
    int step, last = 0;
    int i;

    CHECK(!memcmp(hb_ldac_kbps, want, sizeof want), "ladder differs");
    CHECK(hb_ldac_eqmid_step(HB_LDAC_EQMID_HQ) == 2, "HQ target");
    CHECK(hb_ldac_eqmid_step(HB_LDAC_EQMID_SQ) == 3, "SQ target");
    CHECK(hb_ldac_eqmid_step(HB_LDAC_EQMID_MQ) == 6, "MQ target");
    CHECK(hb_ldac_abr_floor_step(HB_LDAC_EQMID_HQ) == 6, "HQ floor");
    CHECK(hb_ldac_abr_floor_step(HB_LDAC_EQMID_SQ) == 9, "SQ floor");
    CHECK(hb_ldac_abr_floor_step(HB_LDAC_EQMID_MQ) == 14, "MQ floor");

    /* The vendor's step -> row table must walk the ladder in strictly
     * descending bitrate order. */
    for (step = 2; step <= 14; step++) {
        i = hb_ldac_step_index(step);
        CHECK(i >= 0 && i < 13, "step %d -> index %d", step, i);
        CHECK(hb_ldac_kbps[i] < last || step == 2, "step %d not descending", step);
        last = hb_ldac_kbps[i];
    }
    CHECK(hb_ldac_step_index(1) == -1 && hb_ldac_step_index(15) == -1,
          "out-of-range step accepted");
}

static void test_media(void)
{
    avdtp_session s;
    unsigned char payload[660];
    unsigned char pkt[1024];
    int n, i;

    memset(&s, 0, sizeof s);
    s.rtp_seq = 0x1234;
    s.rtp_ts = 0x89ABCDEF;
    s.rtp_ssrc = 0x48524247;
    for (i = 0; i < (int)sizeof payload; i++) payload[i] = (unsigned char)i;

    n = avdtp_build_media(&s, payload, (int)sizeof payload, 256, 2,
                          pkt, (int)sizeof pkt);
    CHECK(n == 13 + 660, "packet length %d", n);
    CHECK(pkt[0] == 0x80 && pkt[1] == 0x60, "RTP header %02x %02x", pkt[0], pkt[1]);
    CHECK(pkt[2] == 0x12 && pkt[3] == 0x34, "sequence %02x %02x", pkt[2], pkt[3]);
    CHECK(pkt[4] == 0x89 && pkt[7] == 0xEF, "timestamp");
    CHECK(pkt[12] == 2, "LDAC frame count byte %02x", pkt[12]);
    CHECK(!memcmp(pkt + 13, payload, sizeof payload), "payload differs");
    CHECK(s.rtp_seq == 0x1235 && s.rtp_ts == 0x89ABCDEF + 256, "RTP counters");
}

static void test_abr(void)
{
    hb_ldac_abr a;
    int s;

    hb_ldac_abr_init(&a, HB_LDAC_EQMID_HQ, 1000);
    CHECK(a.cur == 6 && a.target == 2 && a.floor == 6,
          "HQ starts at step %d (target %d floor %d)", a.cur, a.target, a.floor);

    /* Congestion: 2 steps every 300 ms, down to 14. */
    s = hb_ldac_abr_update(&a, 1300, 6, 8, 0);
    CHECK(s == 8, "queue three quarters full at 300 ms -> %d", s);
    s = hb_ldac_abr_update(&a, 1400, 0, 8, 1);
    CHECK(s == 8, "new drop too soon -> %d", s);
    s = hb_ldac_abr_update(&a, 1700, 6, 8, 1);
    CHECK(s == 10, "still crowded -> %d", s);

    /* Calm: 2 steps back toward HQ, 4 s per step, never past it. */
    s = hb_ldac_abr_update(&a, 6000, 0, 8, 1);
    CHECK(s == 8, "4 s calm -> %d", s);
    s = hb_ldac_abr_update(&a, 8000, 0, 8, 1);
    CHECK(s == 8, "only 2 s since the last step -> %d", s);
    s = hb_ldac_abr_update(&a, 10000, 0, 8, 1);
    CHECK(s == 6, "next calm window -> %d", s);
    s = hb_ldac_abr_update(&a, 14000, 0, 8, 1);
    CHECK(s == 4, "next calm window -> %d", s);
    s = hb_ldac_abr_update(&a, 18000, 0, 8, 1);
    CHECK(s == 2, "reaches HQ -> %d", s);
    s = hb_ldac_abr_update(&a, 30000, 0, 8, 1);
    CHECK(s == 2, "clamped at the preset -> %d", s);

    hb_ldac_abr_hold(&a, 30000, 35000);
    CHECK(a.cur == 6, "hold -> %d", a.cur);
    s = hb_ldac_abr_update(&a, 31000, 0, 8, 1);
    CHECK(s == 6, "during hold -> %d", s);
}

int main(void)
{
    test_ie();
    test_parse();
    test_pick();
    test_ladder();
    test_media();
    test_abr();
    if (failures) {
        printf("ldac: %d failure(s)\n", failures);
        return 1;
    }
    printf("ok   ldac capability element, negotiation, ladder and media framing\n");
    return 0;
}

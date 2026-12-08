/* Host test for the aptX family: capability elements, negotiation,
 * packet framing and the libfreeaptx encoder geometry. */
#include "avdtp.h"
#include "aptx.h"
#include "aptx_enc.h"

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

static void dump(const char *tag, const unsigned char *p, int n)
{
    int i;
    printf("  %s:", tag);
    for (i = 0; i < n; i++) printf(" %02x", p[i]);
    printf("\n");
}

static void test_build(void)
{
    uint8_t cfg1[1] = { 0x12 };
    uint8_t cfg5[5] = { 0x12, 0, 0, 0, 0 };
    uint8_t cfg11[11] = { 0x12, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E,
                          0x0F, 0x10, 0x11, 0x12, 0x13 };
    static const uint8_t want1[11] = {
        0x07, 0x09, 0x00, 0xFF, 0x4F, 0x00, 0x00, 0x00, 0x01, 0x00, 0x12
    };
    static const uint8_t want5[15] = {
        0x07, 0x0D, 0x00, 0xFF, 0xD7, 0x00, 0x00, 0x00, 0x24, 0x00,
        0x12, 0x00, 0x00, 0x00, 0x00
    };
    uint8_t out[32];
    int n;

    n = hb_aptx_build_ie(out, HB_CODEC_APTX, cfg1, 1);
    CHECK(n == 11 && !memcmp(out, want1, 11), "classic IE (%d)", n);
    if (n != 11 || memcmp(out, want1, 11)) dump("got", out, n);

    n = hb_aptx_build_ie(out, HB_CODEC_APTX_HD, cfg5, 5);
    CHECK(n == 15 && !memcmp(out, want5, 15), "HD IE (%d)", n);
    if (n != 15 || memcmp(out, want5, 15)) dump("got", out, n);

    n = hb_aptx_build_ie(out, HB_CODEC_APTX_LL, cfg11, 11);
    CHECK(n == 21 && out[0] == 0x07 && out[1] == 0x13 &&
          !memcmp(out + 4, "\x0A\x00\x00\x00\x02\x00", 6) &&
          !memcmp(out + 10, cfg11, 11), "LL IE (%d)", n);

    CHECK(hb_aptx_build_ie(out, HB_CODEC_SBC, cfg1, 1) == 0, "SBC accepted");
    CHECK(hb_aptx_build_ie(out, HB_CODEC_APTX, cfg5, 5) == 0, "wrong cfg len");
}

static void test_parse_pick(void)
{
    static const uint8_t caps[] = {
        0x01, 0x00,
        0x07, 0x09, 0x00, 0xFF, 0x4F, 0x00, 0x00, 0x00, 0x01, 0x00, 0x12,
        0x07, 0x0D, 0x00, 0xFF, 0xD7, 0x00, 0x00, 0x00, 0x24, 0x00,
        0x12, 0x00, 0x00, 0x00, 0x00,
        0x07, 0x13, 0x00, 0xFF, 0x0A, 0x00, 0x00, 0x00, 0x02, 0x00,
        0x12, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0x01, 0x02, 0x03, 0x04,
        0x05
    };
    hb_aptx_caps c;
    uint8_t cfg[11];
    int len = 0, found;
    const char *why = NULL;

    found = hb_aptx_parse_caps(caps, (int)sizeof caps, &c);
    CHECK(found == ((1 << HB_CODEC_APTX) | (1 << HB_CODEC_APTX_HD) |
                    (1 << HB_CODEC_APTX_LL)), "found %#x", found);
    CHECK(c.have_classic && c.classic[0] == 0x12, "classic mask");
    CHECK(c.have_hd && c.hd[0] == 0x12, "HD mask");
    CHECK(c.have_ll && c.ll[0] == 0x12 && c.ll[1] == 0xAA, "LL cfg");

    CHECK(hb_aptx_pick(&c, HB_CODEC_APTX, cfg, &len, &why) == 1 &&
          len == 1 && cfg[0] == 0x12, "classic pick: %s", why ? why : "?");
    CHECK(hb_aptx_pick(&c, HB_CODEC_APTX_HD, cfg, &len, &why) == 1 &&
          len == 5 && cfg[0] == 0x12 && cfg[1] == 0 && cfg[4] == 0,
          "HD pick: %s", why ? why : "?");
    CHECK(hb_aptx_pick(&c, HB_CODEC_APTX_LL, cfg, &len, &why) == 1 &&
          len == 11 && cfg[0] == 0x12 && cfg[1] == 0xAA && cfg[10] == 0x05,
          "LL pick: %s", why ? why : "?");

    /* 44.1 kHz only, mono only, and absent. */
    c.classic[0] = 0x22;
    CHECK(hb_aptx_pick(&c, HB_CODEC_APTX, cfg, &len, &why) == 0 && why,
          "44.1-only classic accepted");
    c.classic[0] = 0x11;
    CHECK(hb_aptx_pick(&c, HB_CODEC_APTX, cfg, &len, &why) == 0 && why,
          "mono classic accepted");
    c.have_hd = 0;
    CHECK(hb_aptx_pick(&c, HB_CODEC_APTX_HD, cfg, &len, &why) == 0 && why,
          "absent HD accepted");
}

static void test_rates(void)
{
    CHECK(hb_aptx_kbps(HB_CODEC_APTX, 48000) == 384, "classic kbps");
    CHECK(hb_aptx_kbps(HB_CODEC_APTX_HD, 48000) == 576, "HD kbps");
    CHECK(hb_aptx_kbps(HB_CODEC_APTX_LL, 48000) == 384, "LL kbps");
    CHECK(hb_aptx_frame_bytes(HB_CODEC_APTX) == 4, "classic bytes");
    CHECK(hb_aptx_frame_bytes(HB_CODEC_APTX_HD) == 6, "HD bytes");
    CHECK(hb_aptx_frame_bytes(HB_CODEC_APTX_LL) == 4, "LL bytes");
}

static void test_media(void)
{
    avdtp_session s;
    unsigned char payload[600];
    unsigned char pkt[1024];
    int n, i;

    for (i = 0; i < (int)sizeof payload; i++) payload[i] = (unsigned char)i;
    memset(&s, 0, sizeof s);
    s.rtp_seq = 0x1234;
    s.rtp_ts = 0x89ABCDEF;
    s.rtp_ssrc = 0x48524247;

    s.codec.codec = HB_CODEC_APTX;
    n = avdtp_build_media(&s, payload, 400, 400, 100, pkt, (int)sizeof pkt);
    CHECK(n == 400 && !memcmp(pkt, payload, 400), "classic raw frame (%d)", n);
    CHECK(s.rtp_seq == 0x1234 && s.rtp_ts == 0x89ABCDEF,
          "classic advanced RTP counters");

    s.codec.codec = HB_CODEC_APTX_LL;
    n = avdtp_build_media(&s, payload, 400, 400, 100, pkt, (int)sizeof pkt);
    CHECK(n == 400 && !memcmp(pkt, payload, 400), "LL raw frame (%d)", n);
    CHECK(s.rtp_seq == 0x1234 && s.rtp_ts == 0x89ABCDEF,
          "LL advanced RTP counters");

    s.codec.codec = HB_CODEC_APTX_HD;
    n = avdtp_build_media(&s, payload, 600, 400, 100, pkt, (int)sizeof pkt);
    CHECK(n == 612, "HD RTP + payload (%d)", n);
    CHECK(pkt[0] == 0x80 && pkt[1] == 0x60, "HD RTP header");
    CHECK(!memcmp(pkt + 12, payload, 600), "HD payload offset");
    CHECK(s.rtp_seq == 0x1235 && s.rtp_ts == 0x89ABCDEF + 400, "HD RTP counters");

    /* SBC/LDAC keep the 12-byte RTP header and the frame-count octet. */
    s.codec.codec = HB_CODEC_SBC;
    n = avdtp_build_media(&s, payload, 128, 128, 1, pkt, (int)sizeof pkt);
    CHECK(n == 141 && pkt[12] == 1, "SBC frame-count header (%d)", n);
}

static int encode_blocks(int codec, int frames, int *bytes_out)
{
    hb_aptx_enc *e;
    int16_t pcm[4096 * 2];
    int off = 0, blocks = 0, bytes = 0, i;

    for (i = 0; i < 4096 * 2; i++) pcm[i] = (int16_t)((i * 37) & 0xFFFF);
    e = hb_aptx_open(codec, 48000);
    CHECK(e != NULL, "open %s", hb_aptx_name(codec));
    if (!e) return 0;

    while (off < frames) {
        uint8_t out[8];
        int used = 0, bn = 0, n;
        int chunk = frames - off > 1024 ? 1024 : frames - off;
        n = hb_aptx_encode(e, pcm, chunk, &used, out, sizeof out, &bn);
        CHECK(n >= 0, "encode error");
        if (n < 0) break;
        off += used;
        if (n > 0) {
            blocks += bn;
            bytes += n;
        }
        if (used == 0) break;
    }
    hb_aptx_close(e);
    if (bytes_out) *bytes_out = bytes;
    return blocks;
}

static void test_encoder(void)
{
    int bytes, blocks;

    CHECK(hb_aptx_open(HB_CODEC_APTX, 44100) == NULL, "44.1 kHz encoder opened");

    blocks = encode_blocks(HB_CODEC_APTX, 4800, &bytes);
    CHECK(blocks > 1150, "aptX blocks %d", blocks);
    CHECK(bytes == blocks * 4, "aptX bytes %d for %d blocks", bytes, blocks);

    blocks = encode_blocks(HB_CODEC_APTX_HD, 4800, &bytes);
    CHECK(blocks > 1150, "aptX HD blocks %d", blocks);
    CHECK(bytes == blocks * 6, "aptX HD bytes %d for %d blocks", bytes, blocks);

    blocks = encode_blocks(HB_CODEC_APTX_LL, 4800, &bytes);
    CHECK(blocks > 1150, "aptX LL blocks %d", blocks);
    CHECK(bytes == blocks * 4, "aptX LL bytes %d for %d blocks", bytes, blocks);
}

int main(void)
{
    test_build();
    test_parse_pick();
    test_rates();
    test_media();
    test_encoder();
    if (failures) {
        printf("aptx: %d failure(s)\n", failures);
        return 1;
    }
    printf("ok   aptX/HD/LL capability, negotiation, framing and encoder\n");
    return 0;
}

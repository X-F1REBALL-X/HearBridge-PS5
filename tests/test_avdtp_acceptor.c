/* Developed by X-F1REBALL-X. Host test for the headset-driven AVDTP path:
 * our answers to DISCOVER / GET_CAPABILITIES / SET_CONFIGURATION with the
 * AAC SEP (SEID 2) offered on Auto/AAC only, and the codec picked when the
 * headset took that SEP. avdtp.c is included to reach its static helpers;
 * btlink is stubbed and records the last signalling reply. */
#include "../src/a2dp/avdtp.c"

#include <stdarg.h>
#include <stdio.h>

static unsigned char g_tx[256];
static int g_tx_len;
static int fails, checks;

#define CHECK(c, ...) do { checks++; if (c) printf("ok   " __VA_ARGS__); \
    else { fails++; printf("FAIL " __VA_ARGS__); } printf("\n"); } while (0)

void log_line(const char *f, ...) { (void)f; }
long now_ms(void) { return 0; }
const char *hb_codec_key(int c) { (void)c; return "x"; }
int btlink_is_up(const btlink *l) { (void)l; return 1; }
int btlink_pump(btlink *l, int t) { (void)l; (void)t; return 0; }
unsigned btlink_chan_open(btlink *l, unsigned p, int t) { (void)l; (void)p; (void)t; return 0; }
void btlink_chan_close(btlink *l, unsigned s) { (void)l; (void)s; }
void btlink_close_inbound_sdp(btlink *l) { (void)l; }
int btlink_chan_is_open(const btlink *l, unsigned s) { (void)l; (void)s; return 1; }
int btlink_l2_send(btlink *l, unsigned s, const unsigned char *d, int n)
{
    (void)l; (void)s;
    g_tx_len = n < (int)sizeof g_tx ? n : (int)sizeof g_tx;
    memcpy(g_tx, d, (size_t)g_tx_len);
    return 1;
}
int btlink_l2_send_media(btlink *l, unsigned s, const unsigned char *d, int n) { return btlink_l2_send(l, s, d, n); }
void btlink_set_inbound_rx(btlink *l, unsigned p, btlink_rx_fn f, void *u) { (void)l; (void)p; (void)f; (void)u; }
void btlink_set_rx(btlink *l, unsigned s, btlink_rx_fn f, void *u) { (void)l; (void)s; (void)f; (void)u; }
int btlink_wait_rx(btlink *l, unsigned s, unsigned char *o, int m, int t) { (void)l; (void)s; (void)o; (void)m; (void)t; return 0; }
unsigned btlink_chan_peer_mtu(const btlink *l, unsigned s) { (void)l; (void)s; return 672; }
unsigned btlink_chan_find_inbound(const btlink *l, unsigned p) { (void)l; (void)p; return 0; }
unsigned btlink_chan_find_inbound_other(const btlink *l, unsigned p, unsigned n) { (void)l; (void)p; (void)n; return 0; }

static void sig(avdtp_session *s, const unsigned char *cmd, int n)
{
    g_tx_len = 0;
    avdtp_answer_remote(s, 0x40, cmd, n);
}

static void fresh(avdtp_session *s, int want)
{
    memset(s, 0, sizeof *s);
    s->want_codec = want;
    s->int_seid = 1;
}

int main(void)
{
    static avdtp_session s;
    const unsigned char disc[] = { 0x10, 0x01 };
    const unsigned char caps2[] = { 0x20, 0x02, 2 << 2 };
    const unsigned char caps1[] = { 0x20, 0x02, 1 << 2 };
    /* SET_CONFIGURATION: ACP SEID 2 (ours), INT SEID 5 (its), transport,
     * AAC MPEG-4 LC 48 kHz stereo 256 kbps, delay reporting */
    const unsigned char set_aac[] = { 0x30, 0x03, 2 << 2, 5 << 2, 0x01, 0x00,
        0x07, 0x08, 0x00, 0x02, 0x40, 0x00, 0x84, 0x03, 0xE8, 0x00, 0x08, 0x00 };
    unsigned char set_aac_seid1[sizeof set_aac], set_aac_44k[sizeof set_aac];
    const unsigned char set_sbc[] = { 0x30, 0x03, 1 << 2, 3 << 2, 0x01, 0x00,
        0x07, 0x06, 0x00, 0x00, 0x11, 0x15, 2, 53 };
    const unsigned char get_cfg[] = { 0x40, 0x04, 2 << 2 };

    memcpy(set_aac_seid1, set_aac, sizeof set_aac);
    set_aac_seid1[2] = 1 << 2;
    memcpy(set_aac_44k, set_aac, sizeof set_aac);
    set_aac_44k[11] = 0x01;                     /* 44.1 kHz only */
    set_aac_44k[12] = 0x04;

    fresh(&s, HB_CODEC_AUTO);
    sig(&s, disc, 2);
    CHECK(g_tx_len == 6 && (g_tx[0] & 3) == AV_MSG_ACCEPT && g_tx[2] == (1 << 2) && g_tx[4] == (2 << 2),
          "Auto: DISCOVER lists SBC SEID 1 and AAC SEID 2 (%d bytes)", g_tx_len);
    sig(&s, caps2, 3);
    CHECK(g_tx_len == 14 && g_tx[4] == 0x07 && g_tx[5] == 0x08 && g_tx[7] == 0x02 && g_tx[8] == 0xC0 &&
          g_tx[10] == 0x84 && g_tx[11] == 0x04,
          "Auto: GET_CAPABILITIES SEID 2 = AAC LC 48 kHz stereo up to 320 kbps");
    sig(&s, caps1, 3);
    CHECK(g_tx_len == 12 && g_tx[4] == 0x07 && g_tx[7] == 0x00, "Auto: GET_CAPABILITIES SEID 1 = SBC");

    fresh(&s, HB_CODEC_SBC);
    sig(&s, disc, 2);
    CHECK(g_tx_len == 4, "SBC pref: DISCOVER lists only the SBC SEP");
    sig(&s, set_aac, (int)sizeof set_aac);
    CHECK((g_tx[0] & 3) == AV_MSG_REJECT && !s.remote_cfg, "SBC pref: AAC SET_CONFIGURATION refused");

    fresh(&s, HB_CODEC_LDAC);
    sig(&s, disc, 2);
    CHECK(g_tx_len == 4, "LDAC pref: no AAC SEP offered");

    fresh(&s, HB_CODEC_AUTO);
    sig(&s, set_aac_seid1, (int)sizeof set_aac);
    CHECK((g_tx[0] & 3) == AV_MSG_REJECT && !s.remote_cfg, "AAC element on the SBC SEP refused");
    sig(&s, set_aac_44k, (int)sizeof set_aac);
    CHECK((g_tx[0] & 3) == AV_MSG_REJECT && !s.remote_cfg, "AAC without 48 kHz refused");
    sig(&s, set_aac, (int)sizeof set_aac);
    CHECK((g_tx[0] & 3) == AV_MSG_ACCEPT && s.remote_cfg && s.remote_codec == HB_CODEC_AAC &&
          s.remote_seid == 5 && s.delay_on && !memcmp(s.remote_aac, set_aac + 6, HB_AAC_IE_LEN),
          "Auto: AAC SET_CONFIGURATION on SEID 2 accepted, element kept");

    /* the setup path for that case: AAC picked on the headset's SEID */
    memset(&s.sink, 0, sizeof s.sink);
    s.sink.seid = s.remote_seid;
    s.sink.sbc_seid = -1;
    s.sink.ldac_seid = -1;
    s.sink.aac_seid = s.remote_seid;
    s.sink.have_aac = hb_aac_parse_caps(s.remote_aac, HB_AAC_IE_LEN, &s.sink.aac);
    CHECK(pick_codec_config(&s, HB_CODEC_AAC) && s.codec.codec == HB_CODEC_AAC && s.sink.seid == 5 &&
          s.codec.aac.bitrate == 256000,
          "headset-chosen AAC: picked on SEID %d, %u kbps", s.sink.seid, s.codec.aac.bitrate / 1000);
    memcpy(s.aac_cfg, s.remote_aac, HB_AAC_IE_LEN);
    s.configured = 1;
    sig(&s, get_cfg, 3);
    CHECK(g_tx_len == 14 && !memcmp(g_tx + 4, set_aac + 6, HB_AAC_IE_LEN),
          "GET_CONFIGURATION echoes the headset's AAC element");
    sig(&s, disc, 2);
    CHECK(g_tx_len == 6 && !(g_tx[2] & 0x02) && (g_tx[4] & 0x02), "DISCOVER marks the AAC SEP in use");

    fresh(&s, HB_CODEC_AUTO);
    sig(&s, set_sbc, (int)sizeof set_sbc);
    CHECK((g_tx[0] & 3) == AV_MSG_ACCEPT && s.remote_codec == HB_CODEC_SBC && s.remote_sbc[0] == 0x11,
          "Auto: SBC SET_CONFIGURATION on SEID 1 still accepted");

    printf("%s (%d checks, %d failures)\n", fails ? "FAILED" : "ALL OK", checks, fails);
    return fails ? 1 : 0;
}

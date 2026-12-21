/* Developed by X-F1REBALL-X. Builds an AAC media dump through the real
 * packet path (avdtp_build_media + avdtp_dump_*), 1 kHz tone, LATM capped
 * for a 672-byte MTU, so tests/decode_dump can check it like a dump pulled
 * from the console (/data/hearbridge/media_dump with the tone on). The
 * bit rate steps 231 -> 160 -> 128 -> 231 kbps on the way, like the ABR.
 *   test_aac_dump out.bin packets */
#include "aac.h"
#include "aac_enc.h"
#include "avdtp.h"
#include "hsprefs.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv)
{
    static avdtp_session s;
    hb_aac_caps caps;
    hb_aac_config cfg;
    hb_aac_enc *e;
    const char *why = NULL;
    int16_t pcm[1024 * 2];
    uint8_t au[2048], pkt[2048];
    long t = 0;
    int want, sent = 0, i;

    if (argc < 3) { fprintf(stderr, "usage: %s out.bin packets\n", argv[0]); return 2; }
    want = atoi(argv[2]);
    memset(&caps, 0, sizeof caps);
    caps.present = 1;
    caps.obj_mask = HB_AAC_OT_MPEG4_LC;
    caps.freq_mask = HB_AAC_FREQ_48000;
    caps.chan_mask = HB_AAC_CHAN_2;
    if (!hb_aac_pick(&caps, 256000, &cfg, &why)) { fprintf(stderr, "pick: %s\n", why); return 2; }
    s.codec.codec = HB_CODEC_AAC;
    s.codec.aac = cfg;
    memcpy(s.aac_cfg, cfg.ie, HB_AAC_IE_LEN);
    s.aac_cfg_len = HB_AAC_IE_LEN;
    s.rtp_ssrc = 0x48524247;
    s.rtp_seq = 1;
    if (!avdtp_dump_open(&s, argv[1], want)) { fprintf(stderr, "cannot write %s\n", argv[1]); return 2; }
    e = hb_aac_enc_open(48000, 2, 231000, 1, 672 - 12 - 10);
    if (!e) return 2;
    while (s.dump && sent < want + 8) {
        int used, len, n;
        for (i = 0; i < 1024; i++, t++) {
            int16_t v = (int16_t)(12000 * sin(6.283185307179586 * 1000 * t / 48000.0));
            pcm[i * 2] = v;
            pcm[i * 2 + 1] = v;
        }
        /* walk the backoff steps mid-stream like the ABR loop does */
        if (sent == 60 && !hb_aac_enc_set_bitrate(e, 160000)) return 1;
        if (sent == 100 && !hb_aac_enc_set_bitrate(e, 128000)) return 1;
        if (sent == 150 && !hb_aac_enc_set_bitrate(e, 231000)) return 1;
        if (hb_aac_enc_encode(e, pcm, 1024, &used, au, (int)sizeof au, &len) != 1) continue;
        n = avdtp_build_media(&s, au, len, 1024, 1, pkt, (int)sizeof pkt);
        if (n <= 0 || n > 672) { fprintf(stderr, "packet %d: %d B\n", sent, n); return 1; }
        avdtp_dump_packet(&s, pkt, n);
        sent++;
    }
    avdtp_dump_close(&s);
    hb_aac_enc_close(e);
    printf("aac dump: %d packets -> %s\n", want, argv[1]);
    return 0;
}

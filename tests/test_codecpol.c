/* Developed by X-F1REBALL-X. Host test for a2dp/codecpol.c: the codec
 * choices of the stream loop (page picks, refusals, Auto -> AAC, late scan). */
#include "codecpol.h"
#include "hsprefs.h"

#include <stdio.h>

static int fails, checks;
#define CHECK(c, msg) do { checks++; if (c) printf("ok   %s\n", msg); \
    else { fails++; printf("FAIL %s\n", msg); } } while (0)

#define B(c) (1 << (c))
#define SBC_ONLY (B(HB_CODEC_SBC))
#define WITH_AAC (B(HB_CODEC_SBC) | B(HB_CODEC_AAC))
#define WITH_LDAC (B(HB_CODEC_SBC) | B(HB_CODEC_LDAC))

int main(void)
{
    hb_codecpol p;
    hb_codecpol_act a;
    int want;

    CHECK(hb_codecpol_resolve(HB_CODEC_AUTO, WITH_AAC) == HB_CODEC_AAC, "resolve: Auto with AAC = AAC");
    CHECK(hb_codecpol_resolve(HB_CODEC_AUTO, SBC_ONLY) == HB_CODEC_SBC, "resolve: Auto without AAC = SBC");
    CHECK(hb_codecpol_resolve(HB_CODEC_LDAC, WITH_AAC) == HB_CODEC_LDAC, "resolve: explicit pick unchanged");

    /* initiator link, Auto, AAC live: nothing to do */
    hb_codecpol_init(&p);
    want = hb_codecpol_after_setup(&p, HB_CODEC_AUTO, HB_CODEC_AAC, WITH_AAC, 0);
    hb_codecpol_tick(&p, HB_CODEC_AUTO, want, HB_CODEC_AAC, WITH_AAC, 0, 500, &a);
    CHECK(want == HB_CODEC_AUTO && a.req_codec < 0 && !a.auto_aac && !a.rescan, "Auto on AAC: steady, no action");

    /* headset-initiated link: Auto, started on SBC, AAC offered */
    hb_codecpol_init(&p);
    want = hb_codecpol_after_setup(&p, HB_CODEC_AUTO, HB_CODEC_SBC, WITH_AAC, 0);
    hb_codecpol_tick(&p, HB_CODEC_AUTO, want, HB_CODEC_SBC, WITH_AAC, 1, 50, &a);
    CHECK(!a.auto_aac, "Auto->AAC: waits for a steady stream");
    hb_codecpol_tick(&p, HB_CODEC_AUTO, want, HB_CODEC_SBC, WITH_AAC, 1, 100, &a);
    CHECK(a.auto_aac && a.req_codec < 0, "Auto->AAC: moves once at 100 packets");
    hb_codecpol_tick(&p, HB_CODEC_AUTO, want, HB_CODEC_SBC, WITH_AAC, 1, 200, &a);
    CHECK(!a.auto_aac, "Auto->AAC: only once per connection");
    /* the switch ran but the headset stayed on SBC */
    want = hb_codecpol_after_setup(&p, HB_CODEC_AUTO, HB_CODEC_SBC, WITH_AAC, 1);
    CHECK(p.refused & B(HB_CODEC_AAC), "Auto->AAC refused: AAC marked refused");
    hb_codecpol_tick(&p, HB_CODEC_AAC, want, HB_CODEC_SBC, WITH_AAC, 1, 300, &a);
    CHECK(a.req_codec == HB_CODEC_AAC, "page picks AAC after a refusal: tried once more");

    /* Auto, no AAC: stays on SBC */
    hb_codecpol_init(&p);
    want = hb_codecpol_after_setup(&p, HB_CODEC_AUTO, HB_CODEC_SBC, SBC_ONLY, 0);
    hb_codecpol_tick(&p, HB_CODEC_AUTO, want, HB_CODEC_SBC, SBC_ONLY, 1, 1000, &a);
    CHECK(!a.auto_aac && a.req_codec < 0, "Auto without AAC: no move");

    /* the reported bug: SBC picked, then back to Auto */
    hb_codecpol_init(&p);
    want = hb_codecpol_after_setup(&p, HB_CODEC_AUTO, HB_CODEC_AAC, WITH_AAC, 0);
    hb_codecpol_tick(&p, HB_CODEC_AUTO, want, HB_CODEC_AAC, WITH_AAC, 1, 200, &a);
    hb_codecpol_tick(&p, HB_CODEC_SBC, want, HB_CODEC_AAC, WITH_AAC, 1, 250, &a);
    CHECK(a.req_codec == HB_CODEC_SBC, "SBC picked on the page: switch requested");
    want = hb_codecpol_after_setup(&p, HB_CODEC_SBC, HB_CODEC_SBC, WITH_AAC, 1);
    hb_codecpol_tick(&p, HB_CODEC_AUTO, want, HB_CODEC_SBC, WITH_AAC, 1, 300, &a);
    CHECK(a.req_codec == HB_CODEC_AUTO &&
          hb_codecpol_resolve(a.req_codec, WITH_AAC) == HB_CODEC_AAC,
          "back to Auto: switch requested and it resolves to AAC");

    /* saved LDAC pick the headset refuses: streamed on SBC, not retried */
    hb_codecpol_init(&p);
    want = hb_codecpol_after_setup(&p, HB_CODEC_LDAC, HB_CODEC_SBC, WITH_LDAC, 0);
    CHECK(want == HB_CODEC_SBC && (p.refused & B(HB_CODEC_LDAC)), "LDAC refused: want falls to the live SBC");
    hb_codecpol_tick(&p, HB_CODEC_LDAC, want, HB_CODEC_SBC, WITH_LDAC, 0, 100, &a);
    CHECK(a.req_codec < 0, "LDAC refused: not asked again every second");
    hb_codecpol_tick(&p, HB_CODEC_SBC, want, HB_CODEC_SBC, WITH_LDAC, 0, 110, &a);
    hb_codecpol_tick(&p, HB_CODEC_LDAC, want, HB_CODEC_SBC, WITH_LDAC, 0, 120, &a);
    CHECK(a.req_codec == HB_CODEC_LDAC, "LDAC picked again on the page: one more try");

    /* pick of a codec the headset does not offer: ignored */
    hb_codecpol_init(&p);
    want = hb_codecpol_after_setup(&p, HB_CODEC_AUTO, HB_CODEC_SBC, SBC_ONLY, 0);
    hb_codecpol_tick(&p, HB_CODEC_LHDC, want, HB_CODEC_SBC, SBC_ONLY, 0, 100, &a);
    CHECK(a.req_codec < 0, "LHDC not offered: no switch");
    hb_codecpol_tick(&p, HB_CODEC_SBC_XQ, want, HB_CODEC_SBC, SBC_ONLY, 0, 110, &a);
    CHECK(a.req_codec < 0, "SBC-XQ not offered: no switch");

    /* late scan: once, only when the first one failed */
    hb_codecpol_init(&p);
    want = hb_codecpol_after_setup(&p, HB_CODEC_AUTO, HB_CODEC_SBC, SBC_ONLY, 0);
    hb_codecpol_tick(&p, HB_CODEC_AUTO, want, HB_CODEC_SBC, SBC_ONLY, -1, 149, &a);
    CHECK(!a.rescan, "late scan: waits for 150 packets");
    hb_codecpol_tick(&p, HB_CODEC_AUTO, want, HB_CODEC_SBC, SBC_ONLY, -1, 150, &a);
    CHECK(a.rescan, "late scan: runs when the first scan failed");
    hb_codecpol_tick(&p, HB_CODEC_AUTO, want, HB_CODEC_SBC, SBC_ONLY, -1, 400, &a);
    CHECK(!a.rescan, "late scan: only once");
    /* it found AAC: Auto moves next */
    hb_codecpol_tick(&p, HB_CODEC_AUTO, want, HB_CODEC_SBC, WITH_AAC, 1, 410, &a);
    CHECK(a.auto_aac, "late scan found AAC: Auto moves to it");
    hb_codecpol_init(&p);
    hb_codecpol_tick(&p, HB_CODEC_AUTO, HB_CODEC_AUTO, HB_CODEC_SBC, SBC_ONLY, 1, 400, &a);
    CHECK(!a.rescan, "late scan: not when the first scan worked");

    /* a bad pref value never shifts by a negative amount */
    hb_codecpol_init(&p);
    hb_codecpol_tick(&p, -1, HB_CODEC_AUTO, HB_CODEC_SBC, WITH_AAC, -1, 200, &a);
    CHECK(a.req_codec < 0 && a.rescan, "invalid pref: ignored, scan still runs");

    printf("%s (%d checks, %d failures)\n", fails ? "FAILED" : "ALL OK", checks, fails);
    return fails ? 1 : 0;
}

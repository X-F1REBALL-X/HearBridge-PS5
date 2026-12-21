/* Developed by X-F1REBALL-X. See codecpol.h. */
#include "codecpol.h"
#include "hsprefs.h"

#include <string.h>

static int valid(int c) { return c >= 0 && c < HB_CODEC_N; }
static int bit(int c) { return valid(c) ? 1 << c : 0; }

void hb_codecpol_init(hb_codecpol *p)
{
    memset(p, 0, sizeof *p);
    p->last_pref = -1;
}

int hb_codecpol_resolve(int want, int avail)
{
    if (want == HB_CODEC_AUTO)
        return (avail & bit(HB_CODEC_AAC)) ? HB_CODEC_AAC : HB_CODEC_SBC;
    return want;
}

int hb_codecpol_after_setup(hb_codecpol *p, int want, int live, int avail, int switched)
{
    if (want != HB_CODEC_AUTO && live != want) {
        /* the headset did not end up on what was asked: stream what is
         * live; the saved pick stays and is retried if it shows up later */
        if (want > HB_CODEC_AUTO && want < HB_CODEC_N)
            p->refused |= bit(want);
        want = live;
    }
    /* a switch to Auto that should have landed on AAC (offered) but did not */
    if (switched && want == HB_CODEC_AUTO && live != HB_CODEC_AAC && (avail & bit(HB_CODEC_AAC)))
        p->refused |= bit(HB_CODEC_AAC);
    return want;
}

void hb_codecpol_tick(hb_codecpol *p, int pref, int want, int live, int avail,
                      int acc_scan, long pkts, hb_codecpol_act *out)
{
    out->req_codec = -1;
    out->rescan = 0;
    out->auto_aac = 0;
    if (valid(pref)) {
        if (pref != p->last_pref) {
            /* picked on the page (or the first pass): may try it again */
            if (p->last_pref >= 0)
                p->refused &= ~bit(pref);
            p->last_pref = pref;
        }
        if (pref != want && !(p->refused & bit(pref)) &&
            (pref <= HB_CODEC_SBC || (avail & bit(pref))))
            out->req_codec = pref;
    }
    /* headset-initiated link whose codec scan failed: once more, later */
    if (!p->rescanned && acc_scan < 0 && pkts >= HB_CODECPOL_RESCAN_PKTS) {
        p->rescanned = 1;
        out->rescan = 1;
    }
    /* Auto wants AAC over SBC, but a headset-initiated link that started
     * on SBC never triggers a switch (pref == want == Auto). Move it once. */
    if (!p->auto_aac_tried && out->req_codec < 0 && want == HB_CODEC_AUTO &&
        !(p->refused & bit(HB_CODEC_AAC)) && pref == HB_CODEC_AUTO &&
        live != HB_CODEC_AAC && (avail & bit(HB_CODEC_AAC)) &&
        pkts >= HB_CODECPOL_AUTO_AAC_PKTS) {
        p->auto_aac_tried = 1;
        out->auto_aac = 1;
    }
}

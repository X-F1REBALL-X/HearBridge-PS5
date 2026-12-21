/* Developed by X-F1REBALL-X. Codec policy of one headset connection: which
 * codec the stream loop should move to, kept apart from main.c so it can be
 * tested on the host (tests/test_codecpol.c).
 *  - refused: codecs this headset turned down or could not run on this
 *    connection; never asked again until the page picks that codec anew.
 *  - Auto means AAC when the headset offers it, else SBC.
 *  - A headset-initiated link that started on SBC is moved to AAC once
 *    (Auto), and a failed codec scan is retried once, both after the
 *    stream is steady. */
#ifndef HB_CODECPOL_H
#define HB_CODECPOL_H

typedef struct {
    int refused;          /* bitmask of HB_CODEC_* */
    int last_pref;        /* page pick seen last tick (-1 = none yet) */
    int auto_aac_tried;   /* the one Auto -> AAC move was made */
    int rescanned;        /* the one late codec scan was made */
} hb_codecpol;

typedef struct {
    int req_codec;        /* switch to this codec (page pick), -1 = none */
    int rescan;           /* run the late codec scan now */
    int auto_aac;         /* switch Auto -> AAC in place now */
} hb_codecpol_act;

/* Packets of steady stream before the late scan / the Auto -> AAC move. */
#define HB_CODECPOL_RESCAN_PKTS   150
#define HB_CODECPOL_AUTO_AAC_PKTS 100

void hb_codecpol_init(hb_codecpol *p);

/* What Auto (or any request) resolves to with these codecs available. */
int hb_codecpol_resolve(int want, int avail);

/* After a stream setup: want = codec asked, live = codec configured,
 * switched = this setup was an in-place switch. Marks refusals and returns
 * the codec the loop should now consider wanted. */
int hb_codecpol_after_setup(hb_codecpol *p, int want, int live, int avail, int switched);

/* Once per second while streaming. pref = codec picked on the page,
 * acc_scan = avdtp_session.acc_scan, pkts = media packets sent so far. */
void hb_codecpol_tick(hb_codecpol *p, int pref, int want, int live, int avail,
                      int acc_scan, long pkts, hb_codecpol_act *out);

#endif

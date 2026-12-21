/* Developed by X-F1REBALL-X. */
#include "linkq.h"

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

/* Window the drop rate is averaged over. A short burst of a few packets
 * (an LDAC/LHDC bitrate probe) fades out of it in a few seconds; only a
 * sustained stream of drops fills it. */
#define HB_LQ_TAU_MS 10000

void hb_linkq_init(hb_linkq *q)
{
    q->last_drops = 0;
    q->t_last = 0;
    q->acc = 0;
    q->drops_x10 = 0;
}

int hb_linkq_drops_per_min(hb_linkq *q, long dropped, long now)
{
    long d, dt, leak;
    if (!q->t_last || dropped < q->last_drops) {     /* first sample / new link */
        q->t_last = now;
        q->last_drops = dropped;
        q->acc = 0;
        q->drops_x10 = 0;
        return 0;
    }
    dt = now - q->t_last;
    if (dt < 200) return q->drops_x10 / 10;
    if (dt > HB_LQ_TAU_MS) dt = HB_LQ_TAU_MS;         /* a long gap drains it fully */
    d = dropped - q->last_drops;
    /* Leaky integrator: existing drops fade over ~TAU, this sample's add in.
     * No single short sample can spike the rate the way extrapolating a
     * couple of packets over a few hundred ms used to; it takes a sustained
     * stream to build up, and it recovers on its own once drops stop. */
    leak = q->acc * dt / HB_LQ_TAU_MS;
    q->acc = q->acc - leak + d * 1000;
    if (q->acc < 0) q->acc = 0;
    q->drops_x10 = (int)(q->acc * 600L / HB_LQ_TAU_MS);   /* ~drops/min x10 */
    if (q->drops_x10 > 99990) q->drops_x10 = 99990;
    q->t_last = now;
    q->last_drops = dropped;
    return q->drops_x10 / 10;
}

int hb_linkq_rssi_score(int rssi)
{
    if (rssi == HB_RSSI_UNKNOWN || rssi > 20) return -1;
    if (rssi < -20) {                       /* absolute dBm: -50 great, -90 gone */
        return clampi((rssi + 90) * 100 / 40, 0, 100);
    }
    if (rssi >= 0) return 100;              /* inside (or above) the golden range */
    return clampi(100 + rssi * 4, 0, 100);  /* -5 = 80, -10 = 60, -20 = 20 */
}

int hb_linkq_score(int rssi, int lq, int dpm, int backlog, int cap)
{
    int rs = hb_linkq_rssi_score(rssi), radio = -1, s, pen = 0;
    /* Some adapters (cheap Realtek USB sticks, for one) answer Read Link
     * Quality with 0/255 on a perfectly good link. Treat 0 as "not
     * reported" instead of halving an otherwise good RSSI score. */
    int lqs = lq > 0 ? lq * 100 / 255 : -1;
    if (rs >= 0 && lqs >= 0) radio = (rs + lqs) / 2;
    else if (rs >= 0) radio = rs;
    else if (lqs >= 0) radio = lqs;
    /* what the stream sees counts for real: drops hurt more than a weak number */
    /* Drops hurt, but gently at first: a brief probe burst (a handful of
     * packets, a low smoothed rate) barely moves the needle, while a
     * sustained stream still pulls the score down to Weak. */
    if (dpm > 0) pen += dpm <= 24 ? dpm / 4 : clampi(6 + (dpm - 24) * 3 / 4, 0, 70);
    if (cap > 0 && backlog > 0) pen += clampi(backlog * 30 / cap, 0, 30);
    if (radio < 0) {
        if (dpm < 0) return -1;
        radio = 100;                        /* no radio numbers: stream only */
    }
    s = radio - pen;
    return clampi(s, 0, 100);
}

int hb_linkq_bars(int score)
{
    if (score < 0) return 0;
    return score >= 80 ? 4 : score >= 55 ? 3 : score >= 30 ? 2 : 1;
}

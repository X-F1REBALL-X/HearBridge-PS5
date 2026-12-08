/* LDAC (Sony) A2DP wire helpers. See ldac.h. */
#include "ldac.h"

#include <string.h>

const int hb_ldac_kbps[13] = {
    990, 660, 492, 396, 330, 282, 246, 216, 198, 180, 162, 150, 138
};

/* step 2..14 -> row in hb_ldac_kbps[] (the steps are the vendor's own
 * ladder; the intermediate "bitrate_index" tables only matter to the
 * driver's encoder). */

int hb_ldac_parse_caps(const uint8_t *caps, int len, hb_ldac_caps *out)
{
    int i = 0;

    if (out) memset(out, 0, sizeof *out);
    if (!caps || len <= 0 || !out) return 0;
    while (i + 1 < len) {
        unsigned char cat = caps[i];
        unsigned char clen = caps[i + 1];
        if (i + 2 + clen > len) break;
        if (cat == 0x07 && clen >= 2) {
            unsigned char mt = (unsigned char)((caps[i + 2] >> 4) & 0x0F);
            unsigned char ct = caps[i + 3];
            if (mt == 0 && ct == 0xFF && clen >= 10) {
                const uint8_t *d = caps + i + 4;
                uint32_t vendor = (uint32_t)d[0] | ((uint32_t)d[1] << 8) |
                                  ((uint32_t)d[2] << 16) | ((uint32_t)d[3] << 24);
                unsigned codec = (unsigned)d[4] | ((unsigned)d[5] << 8);
                if (vendor == HB_LDAC_VENDOR_ID && codec == HB_LDAC_CODEC_ID) {
                    out->present = 1;
                    out->freq_mask = d[6];
                    out->chan_mask = d[7];
                    return 1;
                }
            }
        }
        i += 2 + clen;
    }
    return 0;
}

int hb_ldac_build_ie(uint8_t out[HB_LDAC_IE_LEN], const uint8_t cfg[2])
{
    static const uint8_t head[10] = {
        0x07, 0x0A,                         /* MEDIA_CODEC, length 10 */
        0x00, 0xFF,                         /* audio, non-A2DP / vendor */
        0x2D, 0x01, 0x00, 0x00,             /* Sony */
        0xAA, 0x00                          /* LDAC */
    };
    if (!out || !cfg) return 0;
    memcpy(out, head, sizeof head);
    out[10] = cfg[0];
    out[11] = cfg[1];
    return HB_LDAC_IE_LEN;
}

int hb_ldac_pick(const hb_ldac_caps *caps, uint8_t cfg[2], const char **why)
{
    if (why) *why = NULL;
    if (!cfg) return 0;
    if (!caps || !caps->present) {
        if (why) *why = "the headset does not advertise LDAC";
        return 0;
    }
    if (!(caps->freq_mask & HB_LDAC_FREQ_48000)) {
        if (why) *why = (caps->freq_mask & HB_LDAC_FREQ_44100)
            ? "the headset takes 44.1 kHz LDAC but not 48 kHz (no resampler)"
            : "the headset takes no 48 kHz LDAC";
        return 0;
    }
    if (!(caps->chan_mask & HB_LDAC_MODE_STEREO)) {
        if (why) *why = (caps->chan_mask & HB_LDAC_MODE_DUAL)
            ? "the headset takes dual-channel LDAC only (needs two stereo streams)"
            : "the headset takes no stereo LDAC";
        return 0;
    }
    cfg[0] = HB_LDAC_FREQ_48000;
    cfg[1] = HB_LDAC_MODE_STEREO;
    return 1;
}

int hb_ldac_eqmid_step(int eqmid)
{
    switch (eqmid) {
    case HB_LDAC_EQMID_HQ: return 2;
    case HB_LDAC_EQMID_SQ: return 3;
    default:               return 6;
    }
}

int hb_ldac_abr_floor_step(int eqmid)
{
    switch (eqmid) {
    case HB_LDAC_EQMID_HQ: return 6;
    case HB_LDAC_EQMID_SQ: return 9;
    default:               return 14;
    }
}

int hb_ldac_step_index(int step)
{
    if (step < 2 || step > 14) return -1;
    return step - 2;
}

void hb_ldac_abr_init(hb_ldac_abr *a, int eqmid, long now_ms)
{
    if (!a) return;
    memset(a, 0, sizeof *a);
    a->target = hb_ldac_eqmid_step(eqmid);
    a->floor = hb_ldac_abr_floor_step(eqmid);
    a->cur = a->floor;
    a->t_change = now_ms;
    a->t_calm = now_ms;
    a->hold_step = 0;
    a->hold_until = -1;
}

void hb_ldac_abr_hold(hb_ldac_abr *a, long now_ms, long until)
{
    if (!a) return;
    a->cur = a->floor;
    a->t_change = now_ms;
    a->t_calm = now_ms;
    a->hold_step = a->floor;
    a->hold_until = until;
}

int hb_ldac_abr_update(hb_ldac_abr *a, long now_ms, int queue, int qmax,
                       long drops)
{
    int crowded;

    if (!a) return 6;
    if (a->hold_step && now_ms < a->hold_until) return a->cur;
    if (a->hold_step) {
        a->hold_step = 0;
        a->hold_until = -1;
        a->t_calm = now_ms;
    }

    crowded = (drops > a->last_drops) || (qmax > 0 && queue * 4 >= qmax * 3);
    a->last_drops = drops;

    if (crowded) {
        a->t_calm = now_ms;
        if (now_ms - a->t_change >= 300) {
            if (a->cur < 14) {
                a->cur = a->cur + 2;
                if (a->cur > 14) a->cur = 14;
                a->t_change = now_ms;
            }
        }
        return a->cur;
    }

    if (now_ms - a->t_calm >= 4000 && now_ms - a->t_change >= 2000) {
        if (a->cur > a->target) {
            a->cur = a->cur - 2;
            if (a->cur < a->target) a->cur = a->target;
            a->t_change = now_ms;
            a->t_calm = now_ms;
        }
    }
    return a->cur;
}

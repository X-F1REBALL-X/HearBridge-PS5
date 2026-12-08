/* libldac adapter. See ldac_enc.h. */
#include "ldac_enc.h"

#include <stdlib.h>
#include <string.h>

#include "ldacBT.h"
#include "ldacBT_ex.h"

/* The dossier's step order (990 … 138 kbps) is the encoder's row order,
 * not its enum order: HQ, SQ, Q0, Q1, MQ, Q2 … Q8, END. */
static const int step_to_eqmid[13] = {
    LDACBT_EQMID_HQ, LDACBT_EQMID_SQ, LDACBT_EQMID_Q0, LDACBT_EQMID_Q1,
    LDACBT_EQMID_MQ, LDACBT_EQMID_Q2, LDACBT_EQMID_Q3, LDACBT_EQMID_Q4,
    LDACBT_EQMID_Q5, LDACBT_EQMID_Q6, LDACBT_EQMID_Q7, LDACBT_EQMID_Q8,
    LDACBT_EQMID_END
};

#define HB_LDAC_BLOCK 128          /* samples/channel per encoder call */
#define HB_LDAC_MTU_REQUIRED 679   /* 2-DH5 payload + libldac header */

struct hb_ldac_enc {
    HANDLE_LDAC_BT h;
    int step;
    int pending;                   /* frames waiting in pending[] */
    int16_t pending_pcm[HB_LDAC_BLOCK * 2];
};

hb_ldac_enc *hb_ldac_open(int peer_mtu, int step, int sample_rate)
{
    hb_ldac_enc *e;
    int eqmid;

    if (peer_mtu < HB_LDAC_MTU_REQUIRED) return NULL;
    if (step < 2) step = 2;
    if (step > 14) step = 14;
    if (sample_rate != 48000) return NULL;   /* HearBridge has no resampler */

    e = calloc(1, sizeof *e);
    if (!e) return NULL;
    e->h = ldacBT_get_handle();
    if (!e->h) {
        free(e);
        return NULL;
    }
    eqmid = step_to_eqmid[step - 2];
    /* libldac accounts for its own 18-byte transport header; our A2DP
     * header is 13 bytes, so +5 makes the budgets line up (660-byte
     * packets at a 679-byte media MTU). */
    if (ldacBT_init_handle_encode(e->h, peer_mtu + 5, eqmid,
                                  LDACBT_CHANNEL_MODE_STEREO,
                                  LDACBT_SMPL_FMT_S16, sample_rate) != 0) {
        ldacBT_free_handle(e->h);
        free(e);
        return NULL;
    }
    e->step = step;
    return e;
}

void hb_ldac_close(hb_ldac_enc *e)
{
    if (!e) return;
    ldacBT_close_handle(e->h);
    ldacBT_free_handle(e->h);
    free(e);
}

int hb_ldac_set_step(hb_ldac_enc *e, int step)
{
    int eqmid;

    if (!e) return -1;
    if (step < 2) step = 2;
    if (step > 14) step = 14;
    eqmid = step_to_eqmid[step - 2];
    if (ldacBT_set_eqmid(e->h, eqmid) != 0) return -1;
    e->step = step;
    return 0;
}

int hb_ldac_current_step(const hb_ldac_enc *e)
{
    return e ? e->step : 0;
}

int hb_ldac_kbps_now(const hb_ldac_enc *e)
{
    return e ? ldacBT_get_bitrate(e->h) : 0;
}

int hb_ldac_encode(hb_ldac_enc *e, const int16_t *pcm, int frames, int *used,
                   uint8_t *out, size_t out_max, int *frame_num)
{
    int off = 0;

    if (used) *used = 0;
    if (frame_num) *frame_num = 0;
    if (!e || !pcm || !out || frames < 0 || out_max < 768) return -1;

    while (off < frames || e->pending == HB_LDAC_BLOCK) {
        int16_t block[HB_LDAC_BLOCK * 2];
        int take, pcm_used = 0, out_sz = (int)out_max, fn = 0;

        if (e->pending > 0) {
            take = HB_LDAC_BLOCK - e->pending;
            if (take > frames - off) take = frames - off;
            memcpy(block, e->pending_pcm,
                   (size_t)e->pending * 2 * sizeof(int16_t));
            memcpy(block + e->pending * 2, pcm + off * 2,
                   (size_t)take * 2 * sizeof(int16_t));
            off += take;
            if (e->pending + take < HB_LDAC_BLOCK) {
                e->pending += take;
                if (used) *used = off;
                return 0;
            }
            e->pending = 0;
        } else {
            take = frames - off;
            if (take > HB_LDAC_BLOCK) take = HB_LDAC_BLOCK;
            if (take < HB_LDAC_BLOCK) {
                /* Keep the tail for the next feed; do not pad and encode
                 * it yet (that would insert silence in the stream). */
                memcpy(e->pending_pcm, pcm + off * 2,
                       (size_t)take * 2 * sizeof(int16_t));
                e->pending = take;
                off += take;
                if (used) *used = off;
                return 0;
            }
            memcpy(block, pcm + off * 2, (size_t)take * 2 * sizeof(int16_t));
            off += take;
        }

        if (ldacBT_encode(e->h, block, &pcm_used, out, &out_sz, &fn) != 0)
            return -1;
        if (used) *used = off;
        if (out_sz > 0) {
            if (frame_num) *frame_num = fn;
            return out_sz;
        }
        if (take < HB_LDAC_BLOCK) break;
    }
    if (used) *used = off;
    return 0;
}

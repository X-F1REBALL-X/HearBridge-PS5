/* vo-aacenc driver + LATM AudioMuxElement packetizer. See aac_enc.h.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "aac_enc.h"

#include "voAAC.h"
#include "voAudio.h"
#include "cmnMemory.h"

#include <stdlib.h>
#include <string.h>

#define HB_AAC_FRAME   1024          /* samples per channel per AAC frame */
#define HB_AAC_MAXCH   2

struct hb_aac_enc {
    VO_AUDIO_CODECAPI api;
    VO_HANDLE h;
    VO_MEM_OPERATOR mem;
    int rate, ch, bitrate, latm, max_au;
    int16_t carry[HB_AAC_FRAME * HB_AAC_MAXCH];
    int carry_n;                     /* frames buffered (per channel) */
};

/* ---- small MSB-first bit writer ---------------------------------------- */
typedef struct { uint8_t *p; int cap; int bitpos; int ok; } bitw;

static void bw_init(bitw *b, uint8_t *p, int cap)
{
    b->p = p; b->cap = cap; b->bitpos = 0; b->ok = 1;
    if (cap > 0) p[0] = 0;
}

static void bw_bits(bitw *b, uint32_t v, int n)
{
    int i;
    for (i = n - 1; i >= 0; i--) {
        int byte = b->bitpos >> 3, bit = 7 - (b->bitpos & 7);
        if (byte >= b->cap) { b->ok = 0; return; }
        if (bit == 7) b->p[byte] = 0;          /* starting a fresh byte */
        if ((v >> i) & 1u) b->p[byte] |= (uint8_t)(1 << bit);
        b->bitpos++;
    }
}

static int bw_bytes(const bitw *b) { return (b->bitpos + 7) >> 3; }

/* AudioSpecificConfig for AAC-LC / 48 kHz / stereo:
 *   audioObjectType (5) = 2, samplingFrequencyIndex (4) = 3 (48000),
 *   channelConfiguration (4) = 2, then GASpecificConfig = 3 zero bits. */
int hb_aac_asc_48k_stereo(uint8_t asc[2])
{
    bitw b;
    bw_init(&b, asc, 2);
    bw_bits(&b, 2, 5);     /* AAC LC */
    bw_bits(&b, 3, 4);     /* 48000 */
    bw_bits(&b, 2, 4);     /* stereo */
    bw_bits(&b, 0, 3);     /* frameLengthFlag, dependsOnCoreCoder, extensionFlag */
    return 2;
}

/* Build a LATM AudioMuxElement (muxConfigPresent = 1) carrying one AAC AU,
 * StreamMuxConfig inline (useSameStreamMux = 0) so any receiver can sync on
 * every frame. Returns the byte length, or 0 if it would not fit. */
static int latm_wrap(const uint8_t *au, int au_len, uint8_t *out, int out_max)
{
    bitw b;
    uint8_t asc[2];
    int i;
    hb_aac_asc_48k_stereo(asc);
    bw_init(&b, out, out_max);
    bw_bits(&b, 0, 1);              /* useSameStreamMux = 0 -> SMC follows */
    /* StreamMuxConfig */
    bw_bits(&b, 0, 1);              /* audioMuxVersion = 0 */
    bw_bits(&b, 1, 1);              /* allStreamsSameTimeFraming = 1 */
    bw_bits(&b, 0, 6);              /* numSubFrames = 0 (one subframe) */
    bw_bits(&b, 0, 4);              /* numProgram = 0 */
    bw_bits(&b, 0, 3);              /* numLayer = 0 */
    bw_bits(&b, asc[0], 8);         /* AudioSpecificConfig (2 bytes) */
    bw_bits(&b, asc[1], 8);
    bw_bits(&b, 0, 3);              /* frameLengthType = 0 (variable, bytes) */
    bw_bits(&b, 0xFF, 8);           /* latmBufferFullness = 0xFF (not used) */
    bw_bits(&b, 0, 1);              /* otherDataPresent = 0 */
    bw_bits(&b, 0, 1);              /* crcCheckPresent = 0 */
    /* PayloadLengthInfo: MuxSlotLengthBytes as a run of 0xFF + remainder */
    for (i = 0; i + 255 <= au_len; i += 255)
        bw_bits(&b, 255, 8);
    bw_bits(&b, (uint32_t)(au_len - i), 8);
    /* PayloadMux: the AU bytes */
    for (i = 0; i < au_len; i++)
        bw_bits(&b, au[i], 8);
    /* byte-align the AudioMuxElement */
    while (b.bitpos & 7)
        bw_bits(&b, 0, 1);
    return b.ok ? bw_bytes(&b) : 0;
}

hb_aac_enc *hb_aac_enc_open(int sample_rate, int channels, int bitrate, int latm,
                            int max_au_bytes)
{
    hb_aac_enc *e;
    VO_CODEC_INIT_USERDATA ud;
    AACENC_PARAM param;

    if (sample_rate != 48000 || channels != 2 || bitrate <= 0)
        return NULL;
    e = (hb_aac_enc *)calloc(1, sizeof *e);
    if (!e)
        return NULL;
    e->rate = sample_rate;
    e->ch = channels;
    e->bitrate = bitrate;
    e->latm = latm;
    e->max_au = max_au_bytes > 0 ? max_au_bytes : 0;

    if (voGetAACEncAPI(&e->api) != VO_ERR_NONE) { free(e); return NULL; }
    e->mem.Alloc = cmnMemAlloc;
    e->mem.Free  = cmnMemFree;
    e->mem.Set   = cmnMemSet;
    e->mem.Copy  = cmnMemCopy;
    e->mem.Check = cmnMemCheck;
    memset(&ud, 0, sizeof ud);
    ud.memflag = VO_IMF_USERMEMOPERATOR;
    ud.memData = &e->mem;
    if (e->api.Init(&e->h, VO_AUDIO_CodingAAC, &ud) != VO_ERR_NONE) { free(e); return NULL; }

    memset(&param, 0, sizeof param);
    param.sampleRate = sample_rate;
    param.bitRate = bitrate;
    param.nChannels = (short)channels;
    param.adtsUsed = 0;                 /* raw AU; LATM is added here */
    param.maxFrameBytes = max_au_bytes > 0 ? max_au_bytes : 0;
    if (e->api.SetParam(e->h, VO_PID_AAC_ENCPARAM, &param) != VO_ERR_NONE) {
        e->api.Uninit(e->h);
        free(e);
        return NULL;
    }
    return e;
}

void hb_aac_enc_close(hb_aac_enc *e)
{
    if (!e)
        return;
    if (e->api.Uninit && e->h)
        e->api.Uninit(e->h);
    free(e);
}

int hb_aac_enc_frame_samples(const hb_aac_enc *e) { (void)e; return HB_AAC_FRAME; }

int hb_aac_enc_set_bitrate(hb_aac_enc *e, int bitrate)
{
    VO_HANDLE nh = NULL;
    VO_CODEC_INIT_USERDATA ud;
    AACENC_PARAM param;

    if (!e || bitrate <= 0)
        return 0;
    if (bitrate == e->bitrate)
        return 1;
    /* A fresh encoder instance with the same frame cap; the old one stays
     * in use if this fails. Buffered input (carry) is kept, so no samples
     * are lost; the new instance only restarts its psychoacoustic state. */
    memset(&ud, 0, sizeof ud);
    ud.memflag = VO_IMF_USERMEMOPERATOR;
    ud.memData = &e->mem;
    if (e->api.Init(&nh, VO_AUDIO_CodingAAC, &ud) != VO_ERR_NONE || !nh)
        return 0;
    memset(&param, 0, sizeof param);
    param.sampleRate = e->rate;
    param.bitRate = bitrate;
    param.nChannels = (short)e->ch;
    param.adtsUsed = 0;
    param.maxFrameBytes = e->max_au;
    if (e->api.SetParam(nh, VO_PID_AAC_ENCPARAM, &param) != VO_ERR_NONE) {
        e->api.Uninit(nh);
        return 0;
    }
    e->api.Uninit(e->h);
    e->h = nh;
    e->bitrate = bitrate;
    return 1;
}
int hb_aac_enc_bitrate(const hb_aac_enc *e) { return e ? e->bitrate : 0; }

int hb_aac_enc_encode(hb_aac_enc *e, const int16_t *pcm, int frames,
                      int *consumed, uint8_t *out, int out_max, int *len)
{
    int take;
    VO_CODECBUFFER in, ob;
    VO_AUDIO_OUTPUTINFO info;
    uint8_t au[2048];

    if (consumed) *consumed = 0;
    if (len) *len = 0;
    if (!e || !pcm || !out || !len || !consumed || frames < 0)
        return -1;

    /* Fill the 1024-frame block. */
    take = HB_AAC_FRAME - e->carry_n;
    if (take > frames) take = frames;
    memcpy(e->carry + e->carry_n * e->ch, pcm, (size_t)take * e->ch * sizeof(int16_t));
    e->carry_n += take;
    *consumed = take;
    if (e->carry_n < HB_AAC_FRAME)
        return 0;                       /* need more input for a full frame */
    e->carry_n = 0;

    memset(&in, 0, sizeof in);
    memset(&ob, 0, sizeof ob);
    memset(&info, 0, sizeof info);
    in.Buffer = (VO_PBYTE)e->carry;
    in.Length = HB_AAC_FRAME * e->ch * (int)sizeof(int16_t);
    if (e->api.SetInputData(e->h, &in) != VO_ERR_NONE)
        return -1;
    ob.Buffer = au;
    ob.Length = (VO_U32)sizeof au;
    {
        int au_len;
        if (e->api.GetOutputData(e->h, &ob, &info) != VO_ERR_NONE)
            return 0;                   /* encoder still priming: no AU yet */
        au_len = (int)ob.Length;
        if (au_len <= 0 || au_len > (int)sizeof au)
            return 0;
        if (!e->latm) {
            if (au_len > out_max)
                return -1;
            memcpy(out, au, (size_t)au_len);
            *len = au_len;
            return 1;
        }
        *len = latm_wrap(au, au_len, out, out_max);
        return *len > 0 ? 1 : -1;
    }
}

#include "avdtp.h"
#include "hsprefs.h"
#include "ldac.h"
#include "log.h"
#include "util.h"

#include <string.h>
#include <stdio.h>

/* AVDTP signal IDs */
#define AV_DISCOVER            0x01
#define AV_GET_CAPABILITIES    0x02
#define AV_SET_CONFIGURATION   0x03
#define AV_OPEN                0x06
#define AV_START               0x07
#define AV_CLOSE               0x08
#define AV_SUSPEND             0x09
#define AV_ABORT               0x0A
#define AV_GET_ALL_CAPABILITIES 0x0C

/* AVDTP signal header octet 0 (Bluetooth AVDTP Spec):
 *   bits 7-4: transaction label
 *   bits 3-2: packet type (0=single, 1=start, 2=continue, 3=end)
 *   bits 1-0: message type (0=command, 1=gen reject, 2=accept, 3=reject)
 * 0.1.0 swapped packet vs message → Accept (msg=2) was read as msg=0. */
#define AV_MSG_COMMAND 0
#define AV_MSG_GEN_REJ 1
#define AV_MSG_ACCEPT  2
#define AV_MSG_REJECT  3

#define AV_PKT_SINGLE  0
#define AV_PKT_START   1
#define AV_PKT_CONT    2
#define AV_PKT_END     3

#define AV_HDR(label, pkt, msg) \
    ((unsigned char)((((label) & 0x0F) << 4) | (((pkt) & 0x03) << 2) | ((msg) & 0x03)))

static unsigned char next_label(avdtp_session *s)
{
    s->label = (unsigned char)((s->label + 1) & 0x0F);
    if (!s->label) s->label = 1;
    return s->label;
}

/* Response wait per transmission. The spec's RTX lets an ACP take
 * well over 2.5 s on OPEN; resending sooner only earns a BAD_STATE reject
 * for the duplicate, so wait ~5 s before a single resend. */
#define AV_RSP_TIMEOUT_MS 5000
#define AV_CMD_TRIES      2
#define AV_ERR_BAD_STATE  0x31

/* Our AAC Source SEP. Offered to a headset that drives the setup only when
 * the request is Auto or AAC, so it can pick AAC straight away instead of
 * SBC followed by an in-place switch. SEID 1 stays SBC. */
#define HB_AAC_SEID 2
static int offer_aac(const avdtp_session *s)
{
    return s->want_codec == HB_CODEC_AUTO || s->want_codec == HB_CODEC_AAC;
}

/* Answer a command the sink sends while we wait for our own response, so
 * a sink-initiated DISCOVER / GET_CAPABILITIES / ABORT neither stalls the
 * sink nor breaks our wait. Response uses the sink's transaction label. */
static void avdtp_answer_remote(avdtp_session *s, unsigned scid,
                                const unsigned char *cmd, int len)
{
    unsigned char r[32];
    unsigned char rlabel = (cmd[0] >> 4) & 0x0F;
    unsigned char sig = cmd[1] & 0x3F;
    int n = 2;

    r[1] = sig;
    switch (sig) {
    case AV_DISCOVER:
        r[0] = AV_HDR(rlabel, AV_PKT_SINGLE, AV_MSG_ACCEPT);
        r[n++] = (unsigned char)(((s->int_seid & 0x3F) << 2) |
                                 (s->configured && s->codec.codec != HB_CODEC_AAC ? 0x02 : 0x00));
        r[n++] = 0x00; /* Audio, TSEP = SRC */
        if (offer_aac(s)) {
            r[n++] = (unsigned char)((HB_AAC_SEID << 2) |
                                     (s->configured && s->codec.codec == HB_CODEC_AAC ? 0x02 : 0x00));
            r[n++] = 0x00;
        }
        break;
    case AV_GET_CAPABILITIES:
    case AV_GET_ALL_CAPABILITIES:
        r[0] = AV_HDR(rlabel, AV_PKT_SINGLE, AV_MSG_ACCEPT);
        r[n++] = 0x01; r[n++] = 0x00;          /* Media Transport */
        if (len >= 3 && (cmd[2] >> 2) == HB_AAC_SEID && offer_aac(s)) {
            /* MPEG-2/4 AAC-LC, 48 kHz, stereo, CBR, up to 320 kbps; the
             * encoder still caps the rate to what fits the media MTU. */
            static const unsigned char aac_caps[10] = {
                0x07, 0x08, 0x00, 0x02, 0xC0, 0x00, 0x84, 0x04, 0xE2, 0x00 };
            memcpy(r + n, aac_caps, sizeof aac_caps);
            n += (int)sizeof aac_caps;
            break;
        }
        r[n++] = 0x07; r[n++] = 0x06;          /* Media Codec */
        r[n++] = 0x00; r[n++] = 0x00;          /* Audio, SBC */
        r[n++] = 0x13; r[n++] = 0xFF;          /* 48 kHz, stereo/joint; all blocks/subbands/alloc */
        r[n++] = 2;    r[n++] = 53;            /* bitpool range */
        break;
    case AV_ABORT:
        /* Abort has no reject; always accept. Our pending command will then
         * be answered or time out on its own. */
        r[0] = AV_HDR(rlabel, AV_PKT_SINGLE, AV_MSG_ACCEPT);
        log_line("avdtp: sink sent ABORT");
        if (s->streaming) s->remote_closed = 1;
        break;
    case 0x04: /* GET_CONFIGURATION: our current config */
        if (!s->configured) goto bad_state;
        r[0] = AV_HDR(rlabel, AV_PKT_SINGLE, AV_MSG_ACCEPT);
        r[n++] = 0x01; r[n++] = 0x00;
        if (s->codec.codec == HB_CODEC_LHDC) {
            r[n++] = 0x07;
            memcpy(r + n, s->lhdc_cfg, LHDC_CIE_LEN);
            n += LHDC_CIE_LEN;
        } else if (s->codec.codec == HB_CODEC_LDAC) {
            n += hb_ldac_build_ie(r + n, s->ldac_cfg);
        } else if (s->codec.codec == HB_CODEC_AAC) {
            memcpy(r + n, s->aac_cfg, HB_AAC_IE_LEN);
            n += HB_AAC_IE_LEN;
        } else {
            r[n++] = 0x07; r[n++] = 0x06;
            r[n++] = 0x00; r[n++] = 0x00;
            memcpy(r + n, s->sbc_cfg, 4); n += 4;
        }
        break;
    case AV_START:     /* sink-initiated start / resume after its suspend */
    case AV_SUSPEND:
        if (!s->media_scid) goto bad_state;
        r[0] = AV_HDR(rlabel, AV_PKT_SINGLE, AV_MSG_ACCEPT);
        log_line("avdtp: sink sent %s", sig == AV_START ? "START" : "SUSPEND");
        break;
    case AV_CLOSE:
        if (!s->configured) goto bad_state;
        r[0] = AV_HDR(rlabel, AV_PKT_SINGLE, AV_MSG_ACCEPT);
        log_line("avdtp: sink sent CLOSE");
        s->remote_closed = 1;
        break;
    case 0x0D: /* DELAY_REPORT: remember it for the latency estimate */
        r[0] = AV_HDR(rlabel, AV_PKT_SINGLE, AV_MSG_ACCEPT);
        if (len >= 5) {
            unsigned d = (unsigned)((cmd[3] << 8) | cmd[4]);
            if (!s->delay_reports || (int)d != s->sink_delay_x10)
                log_line("avdtp: sink delay report %u.%u ms", d / 10, d % 10);
            s->sink_delay_x10 = (int)d;
            s->delay_reports++;
        }
        break;
    case AV_SET_CONFIGURATION: {
        /* The headset drives (Xbox): it configures our SEP. Take it when it
         * is SBC 48 kHz stereo/joint, which the encoder makes. */
        int off = 4, ok = 0, dly = 0, aac = 0;
        unsigned char cfg[4] = { 0, 0, 0, 0 };
        hb_aac_caps ac;
        if (s->configured || len < 4) goto setcfg_bad;
        while (off + 2 <= len) {
            int cat = cmd[off], cl = cmd[off + 1];
            if (off + 2 + cl > len) break;
            if (cat == 0x07 && cl >= 6 && (cmd[off + 2] >> 4) == 0 && cmd[off + 3] == 0) {
                memcpy(cfg, cmd + off + 4, 4);
                ok = (cfg[0] & 0x10) && (cfg[0] & 0x03) && cfg[3] >= cfg[2] && cfg[3] >= 2;
            } else if (cat == 0x07 && cl == HB_AAC_IE_LEN - 2 && (cmd[off + 2] >> 4) == 0 &&
                       cmd[off + 3] == 0x02 && (cmd[2] >> 2) == HB_AAC_SEID && offer_aac(s) &&
                       hb_aac_parse_caps(cmd + off, 2 + cl, &ac) &&
                       (ac.obj_mask & (HB_AAC_OT_MPEG4_LC | HB_AAC_OT_MPEG2_LC)) &&
                       (ac.freq_mask & HB_AAC_FREQ_48000) && (ac.chan_mask & HB_AAC_CHAN_2)) {
                memcpy(s->remote_aac, cmd + off, HB_AAC_IE_LEN);
                ok = aac = 1;
            }
            if (cat == 0x08) dly = 1;
            off += 2 + cl;
        }
        if (!ok) {
            r[0] = AV_HDR(rlabel, AV_PKT_SINGLE, AV_MSG_REJECT);
            r[n++] = 0x07;                      /* media codec category */
            r[n++] = 0x29;                      /* unsupported configuration */
            log_line("avdtp: headset SET_CONFIGURATION refused (cfg %02x %02x: need SBC 48 kHz stereo)",
                     cfg[0], cfg[1]);
            break;
        }
        s->remote_cfg = 1;
        s->remote_seid = cmd[3] >> 2;
        s->remote_codec = aac ? HB_CODEC_AAC : HB_CODEC_SBC;
        memcpy(s->remote_sbc, cfg, 4);
        s->delay_on = dly;
        r[0] = AV_HDR(rlabel, AV_PKT_SINGLE, AV_MSG_ACCEPT);
        if (aac) {
            log_line("avdtp: headset configured us: SEID %d, AAC obj %#x, %u kbps%s",
                     s->remote_seid, ac.obj_mask, ac.max_bitrate / 1000,
                     dly ? ", delay reports" : "");
            break;
        }
        log_line("avdtp: headset configured us: SEID %d, SBC %02x %02x bitpool %u-%u%s",
                 s->remote_seid, cfg[0], cfg[1], cfg[2], cfg[3], dly ? ", delay reports" : "");
        break;
    setcfg_bad:
        r[0] = AV_HDR(rlabel, AV_PKT_SINGLE, AV_MSG_REJECT);
        r[n++] = 0x00;                          /* service category */
        r[n++] = AV_ERR_BAD_STATE;
        break;
    }
    case AV_OPEN:
        if (s->remote_cfg && !s->remote_open) {
            s->remote_open = 1;
            r[0] = AV_HDR(rlabel, AV_PKT_SINGLE, AV_MSG_ACCEPT);
            log_line("avdtp: headset sent OPEN");
            break;
        }
        goto bad_state;
    case 0x05: /* RECONFIGURE */
    bad_state:
    case 0x0B: /* SECURITY_CONTROL */
        r[0] = AV_HDR(rlabel, AV_PKT_SINGLE, AV_MSG_REJECT);
        if (sig == AV_START || sig == AV_SUSPEND)
            r[n++] = (len > 2) ? cmd[2] : 0;    /* failing SEID */
        if (sig == 0x05) r[n++] = 0x00;
        r[n++] = AV_ERR_BAD_STATE;
        break;
    default:
        r[0] = AV_HDR(rlabel, AV_PKT_SINGLE, AV_MSG_GEN_REJ);
        break;
    }
    log_line("avdtp: answered sink signal %#04x (label %u, msg=%u)",
             sig, rlabel, r[0] & 0x03);
    (void)btlink_l2_send(s->link, scid, r, n);
}

/* Signaling traffic outside our own command waits (e.g. while streaming):
 * answer the sink's commands so it never stalls on us. */
static void avdtp_sig_rx(void *ud, unsigned scid, const unsigned char *d, int len)
{
    avdtp_session *s = (avdtp_session *)ud;
    if (!s || len < 2) return;
    if (s->in_cmd && scid == s->sig_scid) return;  /* avdtp_cmd handles it */
    if ((d[0] & 0x03) == AV_MSG_COMMAND &&
        (((d[0] >> 2) & 0x03) == AV_PKT_SINGLE)) {
        avdtp_answer_remote(s, scid, d, len);
        return;
    }
    if (scid != s->sig_scid)
        log_line("avdtp: inbound AVDTP scid %#x: %d bytes (hdr %02x %02x) ignored",
                 scid, len, d[0], d[1]);
}

/* Send command, wait for matching response. Copies response payload (after
 * 2-byte header) into out. Returns message type (2=accept) or -1.
 * A resend keeps the same transaction label, so a late response to the
 * first transmission still matches. If the resend is rejected with
 * BAD_STATE, the first one was evidently accepted: treat as accept. */
static int avdtp_cmd_inner(avdtp_session *s, unsigned char signal,
                     const unsigned char *payload, int plen,
                     unsigned char *out, int out_max, int *out_len)
{
    unsigned char pkt[64];
    unsigned char rsp[256];
    unsigned char label = next_label(s);
    int n = 2 + (plen > 0 ? plen : 0);
    int tries, got;
    int sink_delay = 0;     /* the sink sent DELAY_REPORT while we waited */
    long deadline;

    if (n > (int)sizeof pkt) return -1;
    if (out_len) *out_len = 0;
    pkt[0] = AV_HDR(label, AV_PKT_SINGLE, AV_MSG_COMMAND);
    pkt[1] = (unsigned char)(signal & 0x3F);
    if (plen > 0) memcpy(pkt + 2, payload, (size_t)plen);

    for (tries = 0; tries < (s->quick ? 1 : AV_CMD_TRIES); tries++) {
        if (!btlink_l2_send(s->link, s->sig_scid, pkt, n)) {
            log_line("avdtp: send signal %#04x failed", signal);
            return -1;
        }
        deadline = now_ms() + (s->quick ? 1200 : AV_RSP_TIMEOUT_MS);
        while (now_ms() < deadline) {
            got = btlink_wait_rx(s->link, s->sig_scid, rsp, (int)sizeof rsp, 500);
            if (got < 2) {
                if (!btlink_chan_is_open(s->link, s->sig_scid)) {
                    log_line("avdtp: signaling closed waiting for %#04x", signal);
                    return -1;
                }
                continue;
            }
            {
                unsigned char rlabel = (rsp[0] >> 4) & 0x0F;
                unsigned char pkt_type = (rsp[0] >> 2) & 0x03;
                unsigned char msg = rsp[0] & 0x03;
                unsigned char sig = rsp[1] & 0x3F;
                if (pkt_type != AV_PKT_SINGLE && pkt_type != AV_PKT_END) {
                    log_line("avdtp: multi-packet type %u (len %d) ignored",
                             pkt_type, got);
                    continue;
                }
                if (msg == AV_MSG_COMMAND) {
                    /* A sink sends DELAY_REPORT only once a stream end
                     * point is configured (AVDTP 1.3, 8.19): seen while we
                     * wait for SET_CONFIGURATION, it took ours (#18/#25). */
                    if (signal == 0x03 && sig == 0x0D) sink_delay = 1;
                    avdtp_answer_remote(s, s->sig_scid, rsp, got);
                    continue;
                }
                if (rlabel != label) {
                    log_line("avdtp: stale response label %u sig %#04x msg=%u dropped",
                             rlabel, sig, msg);
                    continue;
                }
                if (msg != AV_MSG_GEN_REJ && sig != signal) {
                    log_line("avdtp: unexpected signal %#04x (wanted %#04x) msg=%u",
                             sig, signal, msg);
                    continue;
                }
                if (out && out_len) {
                    int body = got - 2;
                    if (body > out_max) body = out_max;
                    if (body > 0) memcpy(out, rsp + 2, (size_t)body);
                    *out_len = body > 0 ? body : 0;
                }
                if (msg == AV_MSG_ACCEPT) {
                    log_line("avdtp: signal %#04x accept (%d bytes)%s", signal,
                             got - 2, tries ? " after resend" : "");
                    return AV_MSG_ACCEPT;
                }
                if (msg == AV_MSG_REJECT && tries > 0 && sink_delay) {
                    log_line("avdtp: signal %#04x resend rejected (error %#04x) after the sink's "
                             "delay report: the first one was accepted, continuing",
                             signal, got > 2 ? rsp[got - 1] : 0);
                    if (out_len) *out_len = 0;
                    return AV_MSG_ACCEPT;
                }
                if (msg == AV_MSG_REJECT && tries > 0 && got > 2 &&
                    rsp[got - 1] == AV_ERR_BAD_STATE) {
                    log_line("avdtp: signal %#04x resend got BAD_STATE — first one "
                             "was accepted, continuing", signal);
                    if (out_len) *out_len = 0;
                    return AV_MSG_ACCEPT;
                }
                log_line("avdtp: signal %#04x rejected (msg=%u body0=%#04x error=%#04x)",
                         signal, msg, (got > 2) ? rsp[2] : 0, (got > 2) ? rsp[got - 1] : 0);
                return (int)msg;
            }
        }
        log_line("avdtp: signal %#04x unanswered after %d ms (try %d)", signal,
                 AV_RSP_TIMEOUT_MS, tries + 1);
        if (sink_delay) {
            log_line("avdtp: the sink sent its delay report meanwhile: configuration taken, continuing");
            if (out_len) *out_len = 0;
            return AV_MSG_ACCEPT;
        }
        /* Resend with the SAME label: the response to either copy matches. */
    }
    return -1;
}

static int avdtp_cmd(avdtp_session *s, unsigned char signal,
                     const unsigned char *payload, int plen,
                     unsigned char *out, int out_max, int *out_len)
{
    int r;
    s->in_cmd = 1;
    r = avdtp_cmd_inner(s, signal, payload, plen, out, out_max, out_len);
    s->in_cmd = 0;
    return r;
}

static void log_hex_prefix(const char *tag, const unsigned char *p, int n, int maxn)
{
    char line[160];
    int i, pos = 0, show = n, truncated = 0;
    if (show > maxn) { show = maxn; truncated = 1; }
    for (i = 0; i < show && pos < (int)sizeof line - 4; i++)
        pos += snprintf(line + pos, sizeof line - (size_t)pos, "%02x%s",
                        p[i], (i + 1 < show) ? " " : "");
    log_line("%s (%d): %s%s", tag, n, line, truncated ? "…" : "");
}

/* AVDTP Discover SEP (2 octets), Spec:
 *   octet0: RFA[0] | InUse[1] | SEID[7:2]
 *   octet1: RFA[2:0] | TSEP[3] | MediaType[7:4]
 *   TSEP 0=SRC 1=SNK; MediaType 0=Audio.
 * 0.1.3 wrongly read TSEP from octet0 bit0 (RFA) → every SEP looked like SRC. */
static void parse_sep(const unsigned char *b, int *seid, int *in_use,
                      int *tsep, int *media)
{
    *seid = (b[0] >> 2) & 0x3F;
    *in_use = (b[0] >> 1) & 1;
    *tsep = (b[1] >> 3) & 1;
    *media = (b[1] >> 4) & 0x0F;
}

static int get_caps_for_seid(avdtp_session *s, int seid,
                             unsigned char *rsp, int rsp_max, int *rsp_len)
{
    unsigned char body[1];
    int msg;
    body[0] = (unsigned char)((seid & 0x3F) << 2);
    msg = avdtp_cmd(s, AV_GET_ALL_CAPABILITIES, body, 1, rsp, rsp_max, rsp_len);
    if (msg != AV_MSG_ACCEPT) {
        log_line("avdtp: GetAllCapabilities SEID %d msg=%d — try GetCapabilities",
                 seid, msg);
        msg = avdtp_cmd(s, AV_GET_CAPABILITIES, body, 1, rsp, rsp_max, rsp_len);
    }
    return msg;
}

/* Acceptor path only: the headset drove SET_CONFIGURATION (SBC), so the
 * initiator Discover/GetCaps scan never ran and codec_avail would wrongly
 * show SBC only. Query the sink's SEPs read-only (no SetConfiguration, so
 * the stream the headset just set up is not disturbed) and merge any
 * LDAC / LHDC it advertises into s->sink, so the page shows them and the
 * saved preferred codec can be switched to in place. Failure-tolerant: on
 * any error the accepted SBC stream is kept as-is. */
static void discover_acceptor_codecs(avdtp_session *s)
{
    unsigned char rsp[256], caps[256], disc[64];
    int rsp_len = 0, caps_len = 0, nseid, i, msg;

    msg = avdtp_cmd(s, AV_DISCOVER, NULL, 0, rsp, (int)sizeof rsp, &rsp_len);
    if (msg != AV_MSG_ACCEPT || rsp_len < 2) {
        s->acc_scan = -1;
        log_line("avdtp: codec scan of the headset failed (Discover msg=%d len=%d) — "
                 "only SBC known for now", msg, rsp_len);
        return;
    }
    s->acc_scan = 1;
    if (rsp_len > (int)sizeof disc) rsp_len = (int)sizeof disc;
    memcpy(disc, rsp, (size_t)rsp_len);
    nseid = rsp_len / 2;
    for (i = 0; i < nseid; i++) {
        int seid, in_use, tsep, media;
        avdtp_sink_info tmp;
        parse_sep(disc + i * 2, &seid, &in_use, &tsep, &media);
        if (tsep != 1 || media != 0) continue;       /* Audio Sink only */
        memset(&tmp, 0, sizeof tmp);
        if (get_caps_for_seid(s, seid, caps, (int)sizeof caps, &caps_len) != AV_MSG_ACCEPT)
            continue;
        avdtp_parse_codec_caps(caps, caps_len, &tmp);
        if (tmp.have_sbc && !s->sink.have_sbc) {
            /* the headset took our AAC SEP: learn its SBC SEP for a switch */
            s->sink.have_sbc = 1;
            s->sink.sbc_seid = seid;
            memcpy(s->sink.sbc_caps, tmp.sbc_caps, 4);
            s->sink.bitpool_min = tmp.bitpool_min;
            s->sink.bitpool_max = tmp.bitpool_max;
            log_line("avdtp: SBC on SEID %d (acceptor scan)", seid);
        }
        if (tmp.have_ldac && !s->sink.have_ldac) {
            s->sink.have_ldac = 1;
            s->sink.ldac_seid = seid;
            s->sink.ldac_freq = tmp.ldac_freq;
            s->sink.ldac_chan = tmp.ldac_chan;
            log_line("avdtp: LDAC on SEID %d (acceptor scan)", seid);
        }
        if (tmp.have_lhdc && !s->sink.have_lhdc) {
            s->sink.have_lhdc = 1;
            s->sink.lhdc_seid = seid;
            memcpy(s->sink.lhdc_caps, tmp.lhdc_caps, LHDC_CIE_LEN);
            log_line("avdtp: LHDC on SEID %d (acceptor scan)", seid);
        }
        if (tmp.have_aac && !s->sink.have_aac) {
            s->sink.have_aac = 1;
            s->sink.aac_seid = seid;
            s->sink.aac = tmp.aac;
            log_line("avdtp: AAC on SEID %d (acceptor scan)", seid);
        }
    }
}

static int pick_codec_config(avdtp_session *s, int want)
{
    const char *why = NULL;
    uint8_t caps[4], lcfg[2];
    int sbc_ok;
    hb_ldac_caps lc;

    memcpy(caps, s->sink.sbc_caps, 4);
    caps[2] = (uint8_t)s->sink.bitpool_min;
    caps[3] = (uint8_t)s->sink.bitpool_max;
    sbc_ok = avdtp_sbc_pick(caps, (want == HB_CODEC_LDAC || want == HB_CODEC_LHDC || want == HB_CODEC_AAC) ? HB_CODEC_SBC : want,
                            s->no_xq, &s->codec, &why, s->held_codec, s->held_bp);
    if (sbc_ok) {
        if (s->sink.sbc_seid >= 0)
            s->sink.seid = s->sink.sbc_seid;
        memcpy(s->sbc_cfg, s->codec.cfg, 4);
        s->bitpool = s->codec.start_bp;
        s->sink.sample_rate = 48000;
        s->sink.channels = 2;
        s->sink.joint_stereo = (s->sbc_cfg[0] & 0x01) != 0;
    }

    if (s->sink.have_lhdc)
        s->codec.avail |= 1 << HB_CODEC_LHDC;
    if (s->sink.have_aac)
        s->codec.avail |= 1 << HB_CODEC_AAC;

    if (s->sink.have_ldac) {
        memset(&lc, 0, sizeof lc);
        lc.present = 1;
        lc.freq_mask = s->sink.ldac_freq;
        lc.chan_mask = s->sink.ldac_chan;
        if (hb_ldac_pick(&lc, lcfg, &why)) {
            s->codec.avail |= 1 << HB_CODEC_LDAC;
            if (want == HB_CODEC_LDAC) {
                if (s->sink.ldac_seid >= 0)
                    s->sink.seid = s->sink.ldac_seid;
                s->codec.codec = HB_CODEC_LDAC;
                s->codec.name = "LDAC";
                s->codec.ceil = 0;
                memcpy(s->ldac_cfg, lcfg, 2);
                s->sink.sample_rate = 48000;
                s->sink.channels = 2;
                log_line("codec: LDAC 48 kHz stereo selected on SEID %d "
                         "(sink freq %#04x chan %#04x)", s->sink.seid,
                         lc.freq_mask, lc.chan_mask);
                return 1;
            }
        } else {
            log_line("ldac: NOT SUPPORTED: %s (freq %#04x chan %#04x)",
                     why ? why : "?", lc.freq_mask, lc.chan_mask);
            if (want == HB_CODEC_LDAC)
                log_line("ldac: falling back to SBC");
        }
    } else if (want == HB_CODEC_LDAC) {
        log_line("ldac: the headset did not advertise LDAC — falling back to SBC");
    }

    if (s->sink.have_lhdc) {
        lhdc_config lhcfg;
        s->codec.avail |= 1 << HB_CODEC_LHDC;
        if (want == HB_CODEC_LHDC) {
            if (lhdc_build_config(s->sink.lhdc_caps, LHDC_CIE_LEN, &lhcfg, &why)) {
                if (s->sink.lhdc_seid >= 0)
                    s->sink.seid = s->sink.lhdc_seid;
                s->codec.codec = HB_CODEC_LHDC;
                s->codec.name = "LHDC";
                s->codec.ceil = 0;
                s->codec.cfg_len = LHDC_CIE_LEN;
                s->codec.lhdc = lhcfg;
                memcpy(s->codec.cfg, lhcfg.cfg, LHDC_CIE_LEN);
                s->lhdc_cfg_len = LHDC_CIE_LEN;
                memcpy(s->lhdc_cfg, lhcfg.cfg, LHDC_CIE_LEN);
                s->sink.sample_rate = 48000;
                s->sink.channels = 2;
                s->sink.joint_stereo = 0;
                log_line("codec: LHDC 48 kHz %d-bit, %d kbps selected on SEID %d (range %d-%d)",
                         lhcfg.bits, lhdc_quality_kbps(lhcfg.quality),
                         s->sink.seid, lhcfg.min_kbps, lhcfg.max_kbps);
                return 1;
            }
            log_line("lhdc: NOT SUPPORTED: %s — falling back to SBC", why ? why : "?");
        }
    } else if (want == HB_CODEC_LHDC) {
        log_line("lhdc: the headset did not advertise LHDC — falling back to SBC");
    }

    if (s->sink.have_aac) {
        s->codec.avail |= 1 << HB_CODEC_AAC;
        /* Explicit AAC, or Auto on a headset that offers AAC (AAC > SBC). */
        if (want == HB_CODEC_AAC || want == HB_CODEC_AUTO) {
            hb_aac_config acfg;
            const char *awhy = NULL;
            if (hb_aac_pick(&s->sink.aac, 256000, &acfg, &awhy)) {
                if (s->sink.aac_seid >= 0)
                    s->sink.seid = s->sink.aac_seid;
                s->codec.codec = HB_CODEC_AAC;
                s->codec.name = "AAC";
                s->codec.ceil = 0;
                s->codec.aac = acfg;
                s->codec.cfg_len = HB_AAC_IE_LEN;
                memcpy(s->aac_cfg, acfg.ie, HB_AAC_IE_LEN);
                s->aac_cfg_len = HB_AAC_IE_LEN;
                s->sink.sample_rate = 48000;
                s->sink.channels = 2;
                s->sink.joint_stereo = 0;
                log_line("codec: AAC-LC 48 kHz stereo, %u kbps selected on SEID %d%s",
                         acfg.bitrate / 1000, s->sink.seid,
                         want == HB_CODEC_AUTO ? " (Auto)" : "");
                return 1;
            }
            log_line("aac: NOT SUPPORTED: %s%s", awhy ? awhy : "?",
                     want == HB_CODEC_AAC ? " — falling back to SBC" : "");
        }
    } else if (want == HB_CODEC_AAC) {
        log_line("aac: the headset did not advertise AAC — falling back to SBC");
    }

    if (!sbc_ok) {
        log_line("sbc: NOT SUPPORTED: %s (capabilities %02x)", why ? why : "?", caps[0]);
        return 0;
    }
    log_line("codec: sink takes %s%s%s%s%s; asked %s -> %s (bitpool up to %d)",
             "SBC", (s->codec.avail & (1 << HB_CODEC_SBC_HQ)) ? ", SBC HQ" : "",
             (s->codec.avail & (1 << HB_CODEC_SBC_XQ)) ? ", SBC-XQ" : "",
             (s->codec.avail & (1 << HB_CODEC_LDAC)) ? ", LDAC" : "",
             (s->codec.avail & (1 << HB_CODEC_LHDC)) ? ", LHDC" : "",
             hb_codec_key(want), s->codec.name, s->codec.ceil);
    return 1;
}

static int configure_and_start(avdtp_session *s);

/* Append the negotiated Media Codec element to p; returns its length. */
static int build_codec_element(const avdtp_session *s, unsigned char *p)
{
    if (s->codec.codec == HB_CODEC_LHDC) {
        p[0] = 0x07;
        memcpy(p + 1, s->lhdc_cfg, LHDC_CIE_LEN);
        return 1 + LHDC_CIE_LEN;
    }
    if (s->codec.codec == HB_CODEC_LDAC)
        return hb_ldac_build_ie(p, s->ldac_cfg);
    if (s->codec.codec == HB_CODEC_AAC) {  /* full element: 07 08 + 8 octets */
        memcpy(p, s->aac_cfg, HB_AAC_IE_LEN);
        return HB_AAC_IE_LEN;
    }
    p[0] = 0x07; p[1] = 0x06;             /* Media Codec, length 6 */
    p[2] = 0x00; p[3] = 0x00;             /* audio, SBC */
    memcpy(p + 4, s->sbc_cfg, 4);
    return 8;
}

/* SetConfiguration body: ACP SEID, INT SEID, Media Transport, codec,
 * optionally Delay Reporting. Returns the length. */
static int build_set_config(avdtp_session *s, unsigned char *body, int with_delay)
{
    int n = 0;
    body[n++] = (unsigned char)(s->sink.seid << 2);
    body[n++] = (unsigned char)(s->int_seid << 2);
    body[n++] = 0x01; body[n++] = 0x00;   /* Media Transport */
    n += build_codec_element(s, body + n);
    s->delay_on = 0;
    if (with_delay && s->sink.delay_report) {
        body[n++] = 0x08; body[n++] = 0x00;
        s->delay_on = 1;
    }
    return n;
}

int avdtp_setup(avdtp_session *s, btlink *link, unsigned avdtp_psm, int want_codec, int no_xq)
{
    unsigned char rsp[256];
    int rsp_len = 0;
    int i, nseid;
    int msg;

    memset(s, 0, sizeof *s);
    s->want_codec = want_codec;
    s->no_xq = no_xq;
    s->link = link;
    s->psm = avdtp_psm ? avdtp_psm : AVDTP_PSM;
    s->int_seid = 1; /* our Source SEID */
    s->rtp_ssrc = 0x48524247; /* 'HRBG' */
    s->rtp_seq = 1;
    s->rtp_ts = 0;

    /* The headset may open AVDTP signalling to us first: use that
     * channel instead of opening a second one (which it refuses). */
    {
        long w = now_ms() + 300;
        while (!(s->sig_scid = btlink_chan_find_inbound(link, s->psm)) && now_ms() < w)
            if (btlink_pump(link, 30) < 0) break;
    }
    if (s->sig_scid) {
        log_line("avdtp: using the headset's own signalling channel (scid %#x)", s->sig_scid);
        s->peer_opened = 1;
    } else
        s->sig_scid = btlink_chan_open(link, s->psm, 12000);
    if (!s->sig_scid) {
        unsigned in = btlink_chan_find_inbound(link, s->psm);
        if (in) {
            log_line("avdtp: our signalling refused; using the headset's (scid %#x)", in);
            s->sig_scid = in;
        }
    }
    if (!s->sig_scid) {
        log_line("avdtp: signaling channel failed");
        return 0;
    }

    btlink_set_rx(link, s->sig_scid, avdtp_sig_rx, s);   /* answers anything it sent early */
    btlink_set_inbound_rx(link, BTLINK_PSM_AVDTP, avdtp_sig_rx, s);
    if (s->peer_opened) {
        /* The headset opened signalling: it may drive first (Discover /
         * Get Capabilities / Set Configuration). Answer it for ~1 s. */
        long w = now_ms() + 1000;
        while (now_ms() < w && !s->remote_cfg)
            if (btlink_pump(link, 30) < 0) break;
    }
    if (s->remote_cfg) {
        /* It configured the stream itself: keep its choice, no Discover /
         * SetConfiguration of ours (that would collide with it). */
        int racc = s->remote_codec == HB_CODEC_AAC;
        memset(&s->sink, 0, sizeof s->sink);
        s->sink.seid = s->remote_seid;
        s->sink.sbc_seid = racc ? -1 : s->remote_seid;
        s->sink.ldac_seid = -1;
        if (racc) {
            /* It took our AAC SEP: the sink SEP it named is its AAC one. */
            s->sink.aac_seid = s->remote_seid;
            s->sink.have_aac = hb_aac_parse_caps(s->remote_aac, HB_AAC_IE_LEN, &s->sink.aac);
        } else {
            memcpy(s->sink.sbc_caps, s->remote_sbc, 4);
            s->sink.bitpool_min = s->remote_sbc[2];
            s->sink.bitpool_max = s->remote_sbc[3];
            s->sink.have_sbc = 1;
        }
        s->sink.delay_report = s->delay_on;
        /* Learn LDAC / LHDC / AAC the sink also offers, so codec_avail is
         * right and the saved preferred codec can be switched to (read-only).
         * One short try per command: the headset is still driving its own
         * setup and must not wait on us; a failed scan is retried once the
         * stream is steady (avdtp_rescan_codecs). */
        {
            int q = s->quick;
            s->quick = 1;
            discover_acceptor_codecs(s);
            s->quick = q;
        }
        if (!pick_codec_config(s, racc ? HB_CODEC_AAC : HB_CODEC_SBC) ||
            (racc && s->codec.codec != HB_CODEC_AAC)) {
            s->unsupported_format = 1;
            return 0;
        }
        if (racc) {
            /* Keep its element as configured (GET_CONFIGURATION echoes it). */
            memcpy(s->aac_cfg, s->remote_aac, HB_AAC_IE_LEN);
            s->aac_cfg_len = HB_AAC_IE_LEN;
        }
        return configure_and_start(s);
    }

    /* Discover (we are INT / Source; headset is ACP / Sink) */
    log_line("avdtp: Discover on signaling scid %#x", s->sig_scid);
    msg = avdtp_cmd(s, AV_DISCOVER, NULL, 0, rsp, (int)sizeof rsp, &rsp_len);
    if (msg != AV_MSG_ACCEPT || rsp_len < 2) {
        log_line("avdtp: discover failed (msg=%d len=%d)", msg, rsp_len);
        return 0;
    }
    log_line("avdtp: discover %d SEID(s)", rsp_len / 2);
    log_hex_prefix("avdtp: discover raw", rsp, rsp_len, 32);

    nseid = rsp_len / 2;
    {
        /* Keep Discover list — GetCaps overwrites rsp. */
        unsigned char disc[64];
        unsigned char caps[256];
        int caps_len = 0;
        int fallback_seid = -1;
        int picked = 0;

        if (rsp_len > (int)sizeof disc) rsp_len = (int)sizeof disc;
        memcpy(disc, rsp, (size_t)rsp_len);
        nseid = rsp_len / 2;
        memset(&s->sink, 0, sizeof s->sink);
        s->sink.seid = -1;
        s->sink.sbc_seid = -1;
        s->sink.ldac_seid = -1;
        s->sink.lhdc_seid = -1;
        s->sink.aac_seid = -1;

        for (i = 0; i < nseid; i++) {
            int seid, in_use, tsep, media;
            parse_sep(disc + i * 2, &seid, &in_use, &tsep, &media);
            log_line("avdtp: SEP[%d] seid=%d in_use=%d tsep=%s media=%u raw=%02x %02x",
                     i, seid, in_use, tsep ? "SNK" : "SRC", media,
                     disc[i * 2], disc[i * 2 + 1]);
        }

        /* Query every Audio Sink SEP (unused first, then in-use) so both SBC
         * and vendor codecs (LDAC) on separate SEPs are discovered. */
        {
            int want_in_use;
            for (want_in_use = 0; want_in_use <= 1; want_in_use++) {
                for (i = 0; i < nseid; i++) {
                    int seid, in_use, tsep, media;
                    avdtp_sink_info tmp;
                    parse_sep(disc + i * 2, &seid, &in_use, &tsep, &media);
                    if (tsep != 1 || media != 0) continue; /* need Audio Sink */
                    if (fallback_seid < 0) fallback_seid = seid;
                    if (in_use != want_in_use) continue;

                    memset(&tmp, 0, sizeof tmp);
                    msg = get_caps_for_seid(s, seid, caps, (int)sizeof caps, &caps_len);
                    if (msg != AV_MSG_ACCEPT) {
                        log_line("avdtp: caps failed for SEID %d (msg=%d)", seid, msg);
                        continue;
                    }
                    log_hex_prefix("avdtp: caps raw", caps, caps_len, 48);
                    avdtp_parse_codec_caps(caps, caps_len, &tmp);
                    if (tmp.have_sbc && !s->sink.have_sbc) {
                        s->sink.sbc_seid = seid;
                        memcpy(s->sink.sbc_caps, tmp.sbc_caps, 4);
                        s->sink.have_sbc = 1;
                        s->sink.bitpool_min = tmp.bitpool_min;
                        s->sink.bitpool_max = tmp.bitpool_max;
                        if (tmp.delay_report) s->sink.delay_report = 1;
                        log_line("avdtp: SBC on SEID %d%s", seid, in_use ? " (in-use)" : "");
                    }
                    if (tmp.have_ldac && !s->sink.have_ldac) {
                        s->sink.ldac_seid = seid;
                        s->sink.have_ldac = 1;
                        s->sink.ldac_freq = tmp.ldac_freq;
                        s->sink.ldac_chan = tmp.ldac_chan;
                        if (tmp.delay_report) s->sink.delay_report = 1;
                        log_line("avdtp: LDAC on SEID %d%s", seid, in_use ? " (in-use)" : "");
                    }
                    if (tmp.have_lhdc && !s->sink.have_lhdc) {
                        s->sink.lhdc_seid = seid;
                        s->sink.have_lhdc = 1;
                        memcpy(s->sink.lhdc_caps, tmp.lhdc_caps, LHDC_CIE_LEN);
                        if (tmp.delay_report) s->sink.delay_report = 1;
                        log_line("avdtp: LHDC on SEID %d%s", seid, in_use ? " (in-use)" : "");
                    }
                    if (tmp.have_aac && !s->sink.have_aac) {
                        s->sink.aac_seid = seid;
                        s->sink.have_aac = 1;
                        s->sink.aac = tmp.aac;
                        if (tmp.delay_report) s->sink.delay_report = 1;
                        log_line("avdtp: AAC on SEID %d%s", seid, in_use ? " (in-use)" : "");
                    }
                }
            }
            if (s->sink.have_sbc || s->sink.have_ldac || s->sink.have_lhdc || s->sink.have_aac) {
                if (s->want_codec == HB_CODEC_LHDC && s->sink.have_lhdc)
                    s->sink.seid = s->sink.lhdc_seid;
                else if (s->want_codec == HB_CODEC_LDAC && s->sink.have_ldac)
                    s->sink.seid = s->sink.ldac_seid;
                else if ((s->want_codec == HB_CODEC_AAC || s->want_codec == HB_CODEC_AUTO) && s->sink.have_aac)
                    s->sink.seid = s->sink.aac_seid;
                else
                    s->sink.seid = s->sink.sbc_seid;
                if (s->sink.seid < 0)
                    s->sink.seid = s->sink.have_sbc ? s->sink.sbc_seid
                                 : s->sink.have_aac ? s->sink.aac_seid
                                 : s->sink.have_lhdc ? s->sink.lhdc_seid
                                 : s->sink.ldac_seid;
                picked = 1;
            }
        }

        /* Fallback: any Audio SNK even without advertised SBC — still try SetConfig SBC */
        if (!picked && fallback_seid >= 0) {
            log_line("avdtp: no advertised SBC; fallback SetConfig on Audio SNK %d",
                     fallback_seid);
            memset(&s->sink, 0, sizeof s->sink);
            s->sink.seid = fallback_seid;
            /* Default SBC caps: 48/44.1, joint/stereo, 16 blk, 8 sb, loudness, bp 2-53 */
            s->sink.sbc_caps[0] = 0x3F; /* all rates + all channel modes */
            s->sink.sbc_caps[1] = 0xF5; /* 16/12/8/4 blocks, 8/4 sb, loudness */
            s->sink.sbc_caps[2] = 2;
            s->sink.sbc_caps[3] = 53;
            s->sink.bitpool_min = 2;
            s->sink.bitpool_max = 53;
            s->sink.have_sbc = 1; /* synthetic — we will offer SBC */
            picked = 1;
        }

        /* Last resort: GetCaps on every SEP (including SRC) looking for SBC */
        if (!picked) {
            for (i = 0; i < nseid && !picked; i++) {
                int seid, in_use, tsep, media;
                parse_sep(disc + i * 2, &seid, &in_use, &tsep, &media);
                memset(&s->sink, 0, sizeof s->sink);
                s->sink.seid = seid;
                msg = get_caps_for_seid(s, seid, caps, (int)sizeof caps, &caps_len);
                if (msg != AV_MSG_ACCEPT) continue;
                log_hex_prefix("avdtp: caps raw", caps, caps_len, 48);
                avdtp_parse_codec_caps(caps, caps_len, &s->sink);
                if ((s->want_codec == HB_CODEC_LDAC && s->sink.have_ldac) ||
                    (s->want_codec != HB_CODEC_LDAC && s->sink.have_sbc)) {
                    log_line("avdtp: codec found on SEP seid=%d tsep=%s (last-resort)",
                             seid, tsep ? "SNK" : "SRC");
                    picked = 1;
                }
            }
        }

        if (!picked) {
            log_line("avdtp: the headset has no SBC sink");
            return 0;
        }
    }
    log_line("avdtp: sink %d, SBC caps %02x %02x, bitpool %u-%u%s%s",
             s->sink.seid, s->sink.sbc_caps[0], s->sink.sbc_caps[1],
             (unsigned)s->sink.bitpool_min, (unsigned)s->sink.bitpool_max,
             s->sink.have_ldac ? ", LDAC" : "",
             s->sink.have_lhdc ? ", LHDC" : "");

    if (!pick_codec_config(s, s->want_codec)) {
        s->unsupported_format = 1;
        return 0;
    }

    return configure_and_start(s);
}

/* SET_CONFIGURATION (with fallbacks) + OPEN + media channel + START on the
 * open signalling channel, for the codec already picked in s->codec. */
static int configure_and_start(avdtp_session *s)
{
    btlink *link = s->link;
    unsigned char body[64], rsp[256];
    int rsp_len = 0;
    int msg, sbc_retry = 0;

    if (s->remote_cfg && s->remote_codec == HB_CODEC_AAC) {
        s->configured = 1;
        goto open_step;
    }
    if (s->remote_cfg) {
        /* Its configuration stands (pick_sbc_config stayed inside it). */
        memcpy(s->sbc_cfg, s->remote_sbc, 4);
        s->bitpool_lo = s->sbc_cfg[2];
        s->bitpool_hi = s->sbc_cfg[3];
        if (s->bitpool < s->bitpool_lo) s->bitpool = s->bitpool_lo;
        if (s->bitpool > s->bitpool_hi) s->bitpool = s->bitpool_hi;
        s->configured = 1;
        goto open_step;
    }
    /* SetConfiguration: ACP SEID, INT SEID, Media Transport + Media Codec */
set_config:
    {
        int n;
        n = build_set_config(s, body, 1);
        log_hex_prefix("avdtp: SET_CONFIGURATION body", body, n, 32);
        if (s->codec.codec == HB_CODEC_LHDC) {
            log_line("avdtp: LHDC config %d Hz, %d-bit, %d kbps, range %d-%d",
                     s->codec.lhdc.sample_rate, s->codec.lhdc.bits,
                     lhdc_quality_kbps(s->codec.lhdc.quality),
                     s->codec.lhdc.min_kbps, s->codec.lhdc.max_kbps);
        } else if (s->codec.codec == HB_CODEC_LDAC) {
            log_line("avdtp: LDAC config %02x %02x (48 kHz stereo)",
                     s->ldac_cfg[0], s->ldac_cfg[1]);
        } else if (s->codec.codec == HB_CODEC_AAC) {
            log_line("avdtp: AAC config %u kbps (48 kHz stereo AAC-LC, %s)",
                     s->codec.aac.bitrate / 1000, s->codec.aac.vbr ? "VBR" : "CBR");
        } else {
            log_line("avdtp: SBC config %02x %02x bitpool %u-%u (freq %s, mode %s, "
                     "blocks %s, subbands %s, alloc %s)",
                     s->sbc_cfg[0], s->sbc_cfg[1], s->sbc_cfg[2], s->sbc_cfg[3],
                     (s->sbc_cfg[0] & 0x10) ? "48k" : (s->sbc_cfg[0] & 0x20) ? "44.1k" : "?",
                     (s->sbc_cfg[0] & 0x01) ? "joint" : (s->sbc_cfg[0] & 0x02) ? "stereo" :
                     (s->sbc_cfg[0] & 0x04) ? "dual" : "mono",
                     (s->sbc_cfg[1] & 0x10) ? "16" : (s->sbc_cfg[1] & 0x20) ? "12" :
                     (s->sbc_cfg[1] & 0x40) ? "8" : "4",
                     (s->sbc_cfg[1] & 0x04) ? "8" : "4",
                     (s->sbc_cfg[1] & 0x01) ? "loudness" : "snr");
        }
        msg = avdtp_cmd(s, AV_SET_CONFIGURATION, body, n, rsp, (int)sizeof rsp, &rsp_len);
        if (msg != AV_MSG_ACCEPT && s->delay_on) {
            log_line("avdtp: configuration with delay reporting refused — retrying without");
            n = build_set_config(s, body, 0);
            msg = avdtp_cmd(s, AV_SET_CONFIGURATION, body, n, rsp, (int)sizeof rsp, &rsp_len);
        }
        if (msg != AV_MSG_ACCEPT && s->codec.codec != HB_CODEC_SBC &&
            pick_codec_config(s, HB_CODEC_SBC)) {
            /* The sink refused LDAC/HQ/XQ: plain SBC. */
            log_line("avdtp: %s refused — falling back to SBC",
                     s->want_codec == HB_CODEC_AUTO ? "auto pick" : "requested codec");
            n = build_set_config(s, body, s->delay_on);
            msg = avdtp_cmd(s, AV_SET_CONFIGURATION, body, n, rsp, (int)sizeof rsp, &rsp_len);
        }
        if (msg != AV_MSG_ACCEPT && s->codec.codec == HB_CODEC_SBC &&
            s->sbc_cfg[2] != s->sbc_cfg[3]) {
            /* Some sinks only take a single bitpool: retry fixed (no adaptation). */
            log_line("avdtp: bitpool range %u-%u refused — retrying with fixed bitpool %d",
                     s->sbc_cfg[2], s->sbc_cfg[3], s->bitpool);
            s->sbc_cfg[2] = s->sbc_cfg[3] = (unsigned char)s->bitpool;
            n = build_set_config(s, body, s->delay_on);
            msg = avdtp_cmd(s, AV_SET_CONFIGURATION, body, n, rsp, (int)sizeof rsp, &rsp_len);
        }
        if (msg != AV_MSG_ACCEPT) {
            log_line("avdtp: configuration refused");
            return 0;
        }
        s->bitpool_lo = s->sbc_cfg[2];
        s->bitpool_hi = s->sbc_cfg[3];
        s->configured = 1;
    }

open_step:
    if (s->remote_cfg && !s->remote_open) {
        /* It configured us; OPEN is its move. Give it ~300 ms, then send
         * OPEN ourselves (the Xbox headset waits for us). */
        long w = now_ms() + 300;
        while (now_ms() < w && !s->remote_open)
            if (btlink_pump(link, 20) < 0) break;
    }
    if (!s->remote_open) {
        body[0] = (unsigned char)(s->sink.seid << 2);
        if (s->remote_cfg) log_line("avdtp: headset configured but sent no OPEN — sending OPEN");
        msg = avdtp_cmd(s, AV_OPEN, body, 1, rsp, (int)sizeof rsp, &rsp_len);
        if (msg != AV_MSG_ACCEPT) {
            log_line("avdtp: open refused");
            return 0;
        }
    } else {
        /* It opened: it also opens the media channel. Take that one. */
        long w = now_ms() + 1500;
        while (now_ms() < w &&
               !(s->media_scid = btlink_chan_find_inbound_other(link, s->psm, s->sig_scid)))
            if (btlink_pump(link, 20) < 0) break;
        if (s->media_scid) {
            log_line("avdtp: headset opened the media channel (scid %#x)", s->media_scid);
            goto start_step;
        }
    }

    /* Media channel — same PSM 0x19, separate L2CAP CID (A2DP spec).
     * Close inbound SDP first so a sink's SDP discovery storm cannot fill slots or
     * steal ACL credits during media CFG; keep signaling scid open. */
    btlink_close_inbound_sdp(link);
    {
        long settle = now_ms() + 80;
        while (now_ms() < settle)
            btlink_pump(link, 20);
    }
    log_line("avdtp: opening media L2CAP on PSM %#x (signaling scid %#x kept)",
             s->psm, s->sig_scid);
    s->media_scid = btlink_chan_open(link, s->psm, 16000);
    if (!s->media_scid) {
        log_line("avdtp: media channel failed — retry once after DISC settle");
        {
            long settle = now_ms() + 150;
            while (now_ms() < settle)
                btlink_pump(link, 20);
        }
        /* Ensure signaling still open before retry. */
        if (!btlink_chan_is_open(link, s->sig_scid)) {
            log_line("avdtp: signaling died during media open — abort");
            return 0;
        }
        s->media_scid = btlink_chan_open(link, s->psm, 16000);
    }
    if (!s->media_scid) {
        log_line("avdtp: media channel failed");
        return 0;
    }
    log_line("avdtp: media channel open scid %#x (signaling scid %#x)",
             s->media_scid, s->sig_scid);

    if (s->codec.codec == HB_CODEC_LDAC && !s->remote_cfg && !sbc_retry) {
        unsigned m = btlink_chan_peer_mtu(link, s->media_scid);
        if (m < 679) {
            log_line("avdtp: LDAC needs media MTU 679, the sink has %u — "
                     "closing and falling back to SBC", m);
            sbc_retry = 1;
            body[0] = (unsigned char)(s->sink.seid << 2);
            (void)avdtp_cmd(s, AV_CLOSE, body, 1, rsp, (int)sizeof rsp, &rsp_len);
            btlink_chan_close(link, s->media_scid);
            s->media_scid = 0;
            s->configured = 0;
            if (!pick_codec_config(s, HB_CODEC_SBC)) return 0;
            goto set_config;
        }
        log_line("avdtp: LDAC media MTU %u", m);
    }

start_step:
    /* Start */
    body[0] = (unsigned char)(s->sink.seid << 2);
    msg = avdtp_cmd(s, AV_START, body, 1, rsp, (int)sizeof rsp, &rsp_len);
    if (msg != AV_MSG_ACCEPT) {
        log_line("avdtp: start status %d, streaming anyway", msg);
    }
    s->streaming = 1;
    if (s->codec.codec == HB_CODEC_LHDC) {
        log_line("avdtp: streaming LHDC %d Hz, %d kbps",
                 s->sink.sample_rate, lhdc_quality_kbps(s->codec.lhdc.quality));
    } else if (s->codec.codec == HB_CODEC_LDAC) {
        log_line("avdtp: streaming LDAC %d Hz stereo",
                 s->sink.sample_rate ? s->sink.sample_rate : 48000);
    } else {
        log_line("avdtp: streaming SBC %d Hz, bitpool %d",
                 s->sink.sample_rate, s->bitpool);
    }
    return 1;
}

int avdtp_send_media(avdtp_session *s, const unsigned char *sbc_frames, int len,
                     int samples_in_packet, int n_sbc_frames)
{
    unsigned char pkt[HCI_PKT_MAX];
    int n;
    uint16_t seq0;
    uint8_t lseq0;
    uint32_t ts0;

    if (!s || !s->streaming || !s->media_scid || len <= 0) return 0;
    seq0 = s->rtp_seq; ts0 = s->rtp_ts; lseq0 = s->lhdc_seq;
    n = avdtp_build_media(s, sbc_frames, len, samples_in_packet, n_sbc_frames,
                          pkt, (int)sizeof pkt);
    if (n <= 0) {
        log_line("avdtp: media frame too large (%d)", len);
        return 0;
    }
    {
        /* Never put a packet larger than the sink's media MTU on the air: it
         * may drop it or close the channel. Skip it (counted as a failed
         * send) and keep RTP sequence/timestamp as if it was never built. */
        unsigned mtu = btlink_chan_peer_mtu(s->link, s->media_scid);
        if (mtu >= 48 && (unsigned)n > mtu) {
            static long last_log;
            long t = now_ms();
            s->rtp_seq = seq0; s->rtp_ts = ts0; s->lhdc_seq = lseq0;
            s->oversize++;
            if (t - last_log >= 5000) {
                last_log = t;
                log_line("avdtp: media packet %d B over the sink MTU %u — skipped (%ld so far)",
                         n, mtu, s->oversize);
            }
            return 0;
        }
    }
    if (!btlink_l2_send_media(s->link, s->media_scid, pkt, n)) {
        s->rtp_seq = seq0; s->rtp_ts = ts0; s->lhdc_seq = lseq0;
        return 0;
    }
    avdtp_dump_packet(s, pkt, n);
    return 1;
}

int avdtp_rebind(avdtp_session *s)
{
    unsigned char body[1], rsp[64];
    int rsp_len = 0, sus, st;

    if (!s || !s->link || !s->streaming || !s->sig_scid) return 0;
    body[0] = (unsigned char)(s->sink.seid << 2);
    log_line("avdtp: media channel was re-configured — SUSPEND + START so the headset takes the stream again");
    sus = avdtp_cmd(s, AV_SUSPEND, body, 1, rsp, (int)sizeof rsp, &rsp_len);
    st = avdtp_cmd(s, AV_START, body, 1, rsp, (int)sizeof rsp, &rsp_len);
    log_line("avdtp: re-bind: suspend %s, start %s", sus == AV_MSG_ACCEPT ? "ok" : "refused",
             st == AV_MSG_ACCEPT ? "ok" : "refused");
    return st == AV_MSG_ACCEPT;
}

void avdtp_teardown(avdtp_session *s)
{
    unsigned char body[1], rsp[64];
    int rsp_len = 0;

    if (!s || !s->link) return;
    avdtp_dump_close(s);
    btlink_set_inbound_rx(s->link, BTLINK_PSM_AVDTP, NULL, NULL);
    if (s->streaming && s->sig_scid && !s->remote_closed && btlink_is_up(s->link)) {
        s->quick = 1;   /* shutting down: one short try */
        body[0] = (unsigned char)(s->sink.seid << 2);
        (void)avdtp_cmd(s, AV_CLOSE, body, 1, rsp, (int)sizeof rsp, &rsp_len);
    }
    s->streaming = 0;                   /* closed, or the link is gone (no CLOSE on a dead link) */
    if (s->media_scid) btlink_chan_close(s->link, s->media_scid);
    if (s->sig_scid) btlink_chan_close(s->link, s->sig_scid);
    s->media_scid = s->sig_scid = 0;
}

int avdtp_rescan_codecs(avdtp_session *s)
{
    int before, quick;
    if (!s || !s->link || !s->sig_scid || s->acc_scan >= 0) return 0;
    if (!btlink_chan_is_open(s->link, s->sig_scid)) return 0;
    before = s->codec.avail;
    quick = s->quick;
    s->quick = 1;                       /* one short try: audio keeps flowing */
    log_line("avdtp: retrying the headset codec scan now that the stream is steady");
    discover_acceptor_codecs(s);
    s->quick = quick;
    if (s->sink.have_aac) s->codec.avail |= 1 << HB_CODEC_AAC;
    if (s->sink.have_lhdc) s->codec.avail |= 1 << HB_CODEC_LHDC;
    if (s->sink.have_ldac) {
        hb_ldac_caps lc;
        uint8_t c[2];
        const char *w = NULL;
        memset(&lc, 0, sizeof lc);
        lc.present = 1;
        lc.freq_mask = s->sink.ldac_freq;
        lc.chan_mask = s->sink.ldac_chan;
        if (hb_ldac_pick(&lc, c, &w)) s->codec.avail |= 1 << HB_CODEC_LDAC;
    }
    return s->codec.avail != before;
}

int avdtp_switch_codec(avdtp_session *s, int want_codec, int no_xq)
{
    unsigned char body[1], rsp[64];
    int rsp_len = 0, msg;

    if (!s || !s->link || !s->sig_scid) return 0;
    if (!btlink_chan_is_open(s->link, s->sig_scid)) {
        log_line("avdtp: switch: signalling channel is gone");
        return 0;
    }
    log_line("avdtp: switching codec in place (%s -> %s), the link stays up",
             s->codec.name ? s->codec.name : "?", hb_codec_key(want_codec));
    avdtp_dump_close(s);
    if (s->configured && !s->remote_closed) {
        /* CLOSE releases the stream; the SEP is idle again and takes a
         * new SET_CONFIGURATION. Signalling and the ACL stay up. */
        body[0] = (unsigned char)(s->sink.seid << 2);
        msg = avdtp_cmd(s, AV_CLOSE, body, 1, rsp, (int)sizeof rsp, &rsp_len);
        if (msg != AV_MSG_ACCEPT) {
            log_line("avdtp: switch: CLOSE answered %d — aborting the stream", msg);
            (void)avdtp_cmd(s, AV_ABORT, body, 1, rsp, (int)sizeof rsp, &rsp_len);
        }
    }
    s->streaming = 0;
    s->configured = 0;
    s->remote_closed = 0;
    /* The user picked a codec: from here the source drives the new
     * configuration, even on a sink that configured the first stream. */
    s->remote_cfg = 0;
    s->remote_open = 0;
    if (s->media_scid) {
        btlink_chan_close(s->link, s->media_scid);
        s->media_scid = 0;
    }
    {
        long w = now_ms() + 200;      /* let DISC_RSP and the sink settle */
        while (now_ms() < w)
            if (btlink_pump(s->link, 20) < 0) return 0;
    }
    if (!btlink_chan_is_open(s->link, s->sig_scid)) {
        log_line("avdtp: switch: the headset closed signalling after CLOSE");
        return 0;
    }
    s->want_codec = want_codec;
    s->no_xq = no_xq;
    s->rtp_seq = 1;
    s->rtp_ts = 0;
    s->lhdc_seq = 0;
    s->lhdc_cfg_len = 0;
    s->aac_cfg_len = 0;
    if (!pick_codec_config(s, want_codec) && !pick_codec_config(s, HB_CODEC_SBC))
        return 0;
    return configure_and_start(s);
}

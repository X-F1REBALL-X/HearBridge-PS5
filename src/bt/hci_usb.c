/* hci_usb.c - USB HCI transport (Core spec Vol 4 Part B) over ugen(4).
 *
 * Design notes
 *  - The ugen "fs" interface gives us a table of transfer slots. Each slot
 *    is bound to one endpoint and carries one transfer at a time, so several
 *    slots on the same endpoint give several reads in flight.
 *  - Commands use the synchronous USB_DO_REQUEST ioctl on endpoint 0.
 *  - Received packets land in fixed rings; when a ring is full the oldest
 *    entry is overwritten so fresh traffic is never lost to stale traffic.
 *  - Outgoing ACL frames wait in a ring as well and are handed to the bulk
 *    OUT slot one at a time. A frame that makes no progress for
 *    STALL_SWITCH_MS moves the transmitter onto the spare bulk OUT pipe. */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <dirent.h>

#include <ps5/kernel.h>

#include <dev/usb/usb.h>
#include <dev/usb/usb_ioctl.h>

#include "acl_track.h"
#include "hci_usb.h"
#include "adapter_pref.h"
#include "hcidbg.h"
#include "usb_hci_desc.h"
#include "hci_cmd.h"
#include "log.h"
#include "diag.h"
#include "util.h"
#include "stop.h"
#include "btchip.h"
#include "txpath.h"

enum {
    RING_DEPTH      = 64,
    /* The system stack reads the same endpoints; whoever has a transfer
     * pending gets the packet. Few reads in flight (1.0.0-1.0.2 used 4/4)
     * let it take our L2CAP signalling (e.g. the peer's CFG_REQ). Earlier
     * working builds kept 40 event / 20 ACL reads in flight. Pending
     * transfers are served in order, so the system still takes about
     * 1/(ours + 1) of the events (~2.7% measured on a MediaTek 0e8d:3603;
     * lost Number Of Completed Packets are covered by the timed refill).
     * 62 slots is the ceiling: on fw 13.60 the 63rd FS_OPEN fails with
     * ENOMEM, so more event reads mean fewer ACL reads. */
    READS_EVT       = 40,
    READS_ACL       = 20,
    STALL_SWITCH_MS = 500,
    OP_DISCONNECT   = 0x0406,
    DEF_EVT_EP      = 0x82,
    DEF_ACLIN_EP    = 0x81,
    DEF_ACLOUT_EP   = 0x01,
    /* External adapters use the standard HCI layout when their descriptors
     * cannot be read (BlueV's measured CSR 0a12:0001). */
    EXT_EVT_EP      = 0x81,
    EXT_ACLIN_EP    = 0x82,
    EXT_ACLOUT_EP   = 0x02,
    DEF_MPS         = 16,
    EVT_BUF         = 260,           /* 2-byte header + 255 parameters */
};

/* Slot table layout: event reads, then ACL reads, then the two writers. */
#define SLOT_EVT0   0
#define SLOT_ACL0   (SLOT_EVT0 + READS_EVT)
#define SLOT_OUT    (SLOT_ACL0 + READS_ACL)
#define SLOT_SPARE  (SLOT_OUT + 1)
#define SLOT_COUNT  (SLOT_SPARE + 1)

struct pkt { uint16_t len; unsigned char data[HCI_PKT_MAX]; };

struct ring {
    struct pkt item[RING_DEPTH];
    unsigned   head, count;   /* head = oldest */
    unsigned   overwritten;
};

struct slot {
    int       open, busy;
    uint8_t   addr;
    void     *bufp;
    uint32_t  len;
    unsigned char buf[HCI_PKT_MAX];
};

void (*hci_usb_conn_req_hook)(hci_t hci, const unsigned char *ev, int n);

/* Connection Requests seen in one reap, answered after it (commands are not
 * sent from inside the completion loop). */
#define CREQ_MAX 4
static unsigned char g_creq[CREQ_MAX][16];
static int g_ncreq;

struct usb_hci {
    int    fd;
    int    dead;
    int    external;             /* a USB adapter, ours alone (not the console chip) */
    char   node[32];
    struct usbhci_iface ifc;
    struct usb_fs_endpoint fsep[SLOT_COUNT];
    struct slot sl[SLOT_COUNT];
    int    tx_slot;              /* SLOT_OUT or SLOT_SPARE */
    long   tx_since;             /* when the in-flight frame was started */
    hb_txpath tp;                /* spare pipe use (txpath.h) */
    struct ring evq, aclq, txq;
    /* counters for diag */
    unsigned long n_evt, n_acl_in, n_acl_out, n_cmd, n_err, n_switch, n_rearm;
    int    last_status;
};

/* The open transport, so it is released on any exit path (atexit). */
static struct usb_hci *g_open;

/* ---- rings ------------------------------------------------------------ */

/* Input rings (events, ACL in) evict the oldest when full. The send ring
 * never does (evict = 0): its oldest frame may be on the wire, and dropping
 * a frame could cut a fragmented L2CAP frame. Returns 0 when not stored. */
static int ring_put_ex(struct ring *r, const unsigned char *p, int n, int evict)
{
    struct pkt *dst;
    if (n <= 0) return 0;
    if (n > HCI_PKT_MAX) n = HCI_PKT_MAX;
    if (r->count == RING_DEPTH) {
        if (!evict) return 0;
        r->head = (r->head + 1) % RING_DEPTH;   /* evict the oldest */
        r->count--;
        r->overwritten++;
    }
    dst = &r->item[(r->head + r->count) % RING_DEPTH];
    dst->len = (uint16_t)n;
    memcpy(dst->data, p, (size_t)n);
    r->count++;
    return 1;
}

static void ring_put(struct ring *r, const unsigned char *p, int n)
{
    (void)ring_put_ex(r, p, n, 1);
}

static const struct pkt *ring_peek(const struct ring *r)
{
    return r->count ? &r->item[r->head] : NULL;
}

static void ring_drop(struct ring *r)
{
    if (!r->count) return;
    r->head = (r->head + 1) % RING_DEPTH;
    r->count--;
}

/* Remove every frame for ACL handle h, keeping the order of the rest.
 * keep_head: the oldest frame is in flight on the writer, leave it. */
static int ring_drop_handle(struct ring *r, int h, int keep_head)
{
    unsigned i, o = 0, n = r->count;
    int gone = 0;
    for (i = 0; i < n; i++) {
        struct pkt *p = &r->item[(r->head + i) % RING_DEPTH];
        if ((i || !keep_head) && hb_acl_frame_handle(p->data, p->len) == h) { gone++; continue; }
        if (o != i) r->item[(r->head + o) % RING_DEPTH] = *p;
        o++;
    }
    r->count = o;
    return gone;
}

static int ring_take(struct ring *r, unsigned char *dst, int cap)
{
    const struct pkt *p = ring_peek(r);
    int n;
    if (!p || !dst || cap <= 0) return 0;
    n = p->len < cap ? p->len : cap;
    memcpy(dst, p->data, (size_t)n);
    ring_drop(r);
    return n;
}

/* ---- ugen fs plumbing --------------------------------------------------- */

static int slot_bind(struct usb_hci *u, int idx, uint8_t addr)
{
    struct usb_fs_open op;
    memset(&op, 0, sizeof op);
    op.ep_index   = (uint8_t)idx;
    op.ep_no      = addr;
    op.max_bufsize = HCI_PKT_MAX;
    op.max_frames = 1;
    if (ioctl(u->fd, USB_FS_OPEN, &op) < 0) {
        log_line("hci_usb: FS_OPEN slot %d ep 0x%02x: %s", idx, addr,
                 strerror(errno));
        return 0;
    }
    u->sl[idx].open = 1;
    u->sl[idx].addr = addr;
    u->sl[idx].bufp = u->sl[idx].buf;
    u->fsep[idx].ppBuffer = &u->sl[idx].bufp;
    u->fsep[idx].pLength  = &u->sl[idx].len;
    u->fsep[idx].nFrames  = 1;
    return 1;
}

static int slot_go(struct usb_hci *u, int idx, uint32_t len, uint16_t flags)
{
    struct usb_fs_start st;
    struct slot *s = &u->sl[idx];
    if (!s->open || s->busy) return 0;
    s->len = len;
    u->fsep[idx].nFrames = 1;
    u->fsep[idx].aFrames = 0;
    u->fsep[idx].flags   = flags;
    u->fsep[idx].timeout = USB_FS_TIMEOUT_NONE;
    u->fsep[idx].status  = 0;
    st.ep_index = (uint8_t)idx;
    if (ioctl(u->fd, USB_FS_START, &st) < 0) {
        u->n_err++;
        if (errno == ENXIO || errno == ENODEV) u->dead = 1;
        return 0;
    }
    s->busy = 1;
    return 1;
}

static void slot_abort(struct usb_hci *u, int idx)
{
    struct usb_fs_stop sp;
    if (!u->sl[idx].busy) return;
    sp.ep_index = (uint8_t)idx;
    (void)ioctl(u->fd, USB_FS_STOP, &sp);
    u->sl[idx].busy = 0;
}

/* #34 share mode. ugen cannot peek: a read we keep armed takes the next
 * packet off the pipe whatever its handle or address, and nothing can hand it
 * back to the system stack. So "only our link's traffic" is approximated by
 * keeping as few reads armed as our own link needs right now; the system's
 * own pending reads then take the rest (the DualSense's HID reports, its
 * link events and connection requests):
 *   - our command just sent (HB_FULL_MS), or connecting / pairing / a saved
 *     headset rejoining (sticky): every event read; ACL reads in full only
 *     while connecting (L2CAP / AVDTP setup needs every packet),
 *   - streaming: SHARE_EVT event and SHARE_ACL ACL reads,
 *   - idle (no link of ours): SHARE_EVT event reads, no ACL read at all.
 * Lost Number Of Completed Packets are covered by the timed refill. */
enum { SHARE_EVT = 4, SHARE_ACL = 2, HB_FULL_MS = 8000 };
static long g_full_until;
static int  g_hint_stream, g_hint_busy, g_hint_sticky;
static int  g_mode_evt = -1, g_mode_acl = -1;   /* reads armed per kind now */
static long g_yield_until2;               /* mirror of the yield (declared before reap) */

void hci_usb_hint(int streaming, int connecting, int sticky)
{
    g_hint_stream = streaming;
    g_hint_busy = connecting;
    g_hint_sticky = sticky;
}

static void want_counts(const struct usb_hci *u, int *ne, int *na)
{
    int full;
    if (u->external) {                 /* our adapter: nobody else reads these pipes */
        *ne = READS_EVT;
        *na = READS_ACL;
        return;
    }
    full = now_ms() < g_full_until;
    if (now_ms() < g_yield_until2) { *ne = *na = 0; return; }
    *ne = (full || g_hint_busy || g_hint_sticky) ? READS_EVT : SHARE_EVT;
    *na = (full || g_hint_busy) ? READS_ACL : g_hint_stream ? SHARE_ACL : 0;
}

static int slot_wanted(const struct usb_hci *u, int idx)
{
    int ne, na;
    want_counts(u, &ne, &na);
    if (idx >= SLOT_EVT0 && idx < SLOT_ACL0) return idx - SLOT_EVT0 < ne;
    if (idx >= SLOT_ACL0 && idx < SLOT_OUT) return idx - SLOT_ACL0 < na;
    return 1;
}

static void arm_read(struct usb_hci *u, int idx)
{
    if (!u->external && !slot_wanted(u, idx)) return;
    (void)slot_go(u, idx, HCI_PKT_MAX, USB_FS_FLAG_SINGLE_SHORT_OK);
}

/* Applies the current counts; extra reads are cancelled on the way down. */
static void share_step(struct usb_hci *u)
{
    int ne, na, k;
    if (u->external) return;           /* every read stays armed */
    want_counts(u, &ne, &na);
    if (ne == g_mode_evt && na == g_mode_acl) return;
    g_mode_evt = ne;
    g_mode_acl = na;
    for (k = SLOT_EVT0; k < SLOT_OUT; k++)
        if (u->sl[k].busy && !slot_wanted(u, k)) slot_abort(u, k);
    log_line("hci_usb: reads armed: %d event / %d ACL (%s)", ne, na,
             now_ms() < g_full_until ? "our command" : g_hint_busy ? "connecting" :
             g_hint_sticky ? "headset rejoin" : g_hint_stream ? "streaming, shared" : "idle, shared");
}

/* Hand the oldest queued ACL frame to the active writer, if it is idle. */
static void tx_kick(struct usb_hci *u)
{
    const struct pkt *p;
    struct slot *w = &u->sl[u->tx_slot];
    if (w->busy || !(p = ring_peek(&u->txq))) return;
    memcpy(w->buf, p->data, p->len);
    if (slot_go(u, u->tx_slot, p->len, USB_FS_FLAG_FORCE_SHORT))
        u->tx_since = now_ms();
}

/* Back onto the primary bulk OUT; the frame in flight on the spare (if
 * any) stays at the head of txq and goes out again on the primary. */
static void tx_primary(struct usb_hci *u, const char *why)
{
    if (u->tx_slot == SLOT_OUT) return;
    slot_abort(u, SLOT_SPARE);
    u->tx_slot = SLOT_OUT;
    log_line("hci_usb: back on bulk OUT 0x%02x (%s)", u->sl[SLOT_OUT].addr, why);
    tx_kick(u);
}

static void tx_watchdog(struct usb_hci *u)
{
    if (hb_txpath_check(&u->tp, now_ms())) {
        tx_primary(u, "the spare pipe completed nothing, not using it again");
        return;
    }
    if (!u->sl[u->tx_slot].busy) return;
    if (now_ms() - u->tx_since < STALL_SWITCH_MS) return;
    if (u->tx_slot != SLOT_OUT) return;
    if (!hb_txpath_stall(&u->tp, u->sl[SLOT_SPARE].open, now_ms())) return;
    log_line("hci_usb: bulk OUT 0x%02x stuck %d ms, moving to 0x%02x",
             u->sl[SLOT_OUT].addr, STALL_SWITCH_MS, u->sl[SLOT_SPARE].addr);
    slot_abort(u, SLOT_OUT);
    u->tx_slot = SLOT_SPARE;
    u->n_switch++;
    tx_kick(u);   /* the same frame is still at the head of txq */
}

/* Drain every finished transfer. Returns 1 if new input was queued. */
/* #34 yield state (see hci_usb_yield). */
static long g_yield_until;
static int  g_yielding;
static unsigned long g_yields;

/* #34 debug: ACL frames we took, per handle, logged every 10 s. A handle
 * that is not our headset's is traffic the system lost (a pad's HID). */
static int  g_acl_h[4], g_acl_c[4];
static long g_acl_t0;
static void acl_in_note(int h)
{
    int i;
    long now = now_ms();
    for (i = 0; i < 4; i++) {
        if (g_acl_c[i] && g_acl_h[i] == h) { g_acl_c[i]++; break; }
        if (!g_acl_c[i]) { g_acl_h[i] = h; g_acl_c[i] = 1; break; }
    }
    if (!g_acl_t0) g_acl_t0 = now;
    if (now - g_acl_t0 >= 10000) {
        log_line("hci_usb: ACL in taken in %ld ms: %#05x x%d, %#05x x%d, %#05x x%d, %#05x x%d (%s)",
                 now - g_acl_t0, g_acl_h[0], g_acl_c[0], g_acl_h[1], g_acl_c[1],
                 g_acl_h[2], g_acl_c[2], g_acl_h[3], g_acl_c[3],
                 g_mode_acl >= READS_ACL ? "full" : "shared");
        memset(g_acl_c, 0, sizeof g_acl_c);
        g_acl_t0 = now;
    }
}

static int reap(struct usb_hci *u)
{
    struct usb_fs_complete c;
    int got = 0;
    for (;;) {
        int idx, st;
        struct slot *s;
        memset(&c, 0, sizeof c);
        if (ioctl(u->fd, USB_FS_COMPLETE, &c) < 0) {
            if (errno == ENXIO || errno == ENODEV) u->dead = 1;
            break;                          /* EBUSY: nothing more */
        }
        idx = c.ep_index;
        if (idx >= SLOT_COUNT) continue;
        s = &u->sl[idx];
        s->busy = 0;
        st = u->fsep[idx].status;
        if (st) { u->n_err++; u->last_status = st; }

        if (idx >= SLOT_EVT0 && idx < SLOT_ACL0) {
            if (!st && s->len >= 2) {
                int dh = hb_evt_disc_handle(s->buf, (int)s->len);
                if (hb_evt_is_nocp(s->buf, (int)s->len)) hb_txpath_nocp(&u->tp);
                if (dh >= 0) {
                    /* The controller freed this handle's buffers: drop what
                     * we still hold for it, and start the next link on the
                     * primary pipe. */
                    /* (a frame already in flight finishes on its own: the
                     * controller takes and discards it) */
                    int gone = ring_drop_handle(&u->txq, dh, u->sl[u->tx_slot].busy);
                    if (gone) log_line("hci_usb: %d queued frame(s) for closed handle %#05x dropped", gone, dh);
                    if (hb_txpath_disc(&u->tp)) tx_primary(u, "link closed");
                    else tx_kick(u);
                }
                acl_track_event(s->buf, (int)s->len, now_ms());   /* every link, any owner */
                if (s->buf[0] == 0x04 && s->len >= 12 && g_ncreq < CREQ_MAX)
                    memcpy(g_creq[g_ncreq++], s->buf, 12);
                ring_put(&u->evq, s->buf, (int)s->len); u->n_evt++; got = 1;
            }
            if (!g_yielding) arm_read(u, idx);
        } else if (idx >= SLOT_ACL0 && idx < SLOT_OUT) {
            if (!st && s->len >= 4) {
                acl_in_note(hb_acl_frame_handle(s->buf, (int)s->len));
                ring_put(&u->aclq, s->buf, (int)s->len); u->n_acl_in++; got = 1;
            }
            if (!g_yielding) arm_read(u, idx);
        } else if (idx == u->tx_slot) {
            if (!st) { ring_drop(&u->txq); u->n_acl_out++; hb_txpath_sent(&u->tp); }
            else {
                /* Do not spin on a bad frame. Its L2CAP frame cannot be
                 * completed now, so its queued continuation fragments go
                 * too: the headset never sees a cut frame glued to the next. */
                const struct pkt *hd = ring_peek(&u->txq);
                int h = hd ? hb_acl_frame_handle(hd->data, hd->len) : -1, cut = 0;
                ring_drop(&u->txq);
                while ((hd = ring_peek(&u->txq)) && hb_acl_frame_is_cont(hd->data, hd->len) &&
                       hb_acl_frame_handle(hd->data, hd->len) == h) {
                    ring_drop(&u->txq);
                    cut++;
                }
                log_line("hci_usb: send failed (status %d), frame dropped%s", st,
                         cut ? " with the rest of its L2CAP frame" : "");
            }
            tx_kick(u);
        }
    }
    return got;
}

/* ---- hci_ops ------------------------------------------------------------ */

static int op_next_event(void *self, unsigned char *dst, int cap)
{
    int n = ring_take(&((struct usb_hci *)self)->evq, dst, cap);
    if (n > 0) hcidbg_event(dst, n);
    return n;
}

static int op_next_acl(void *self, unsigned char *dst, int cap)
{
    return ring_take(&((struct usb_hci *)self)->aclq, dst, cap);
}

static const hci_ops usb_ops;

/* Answer (or hand over) every Connection Request read so far, and give the
 * hook its periodic tick (ev NULL). */
static void creq_flush(struct usb_hci *u)
{
    hci_t h;
    int i, n = g_ncreq;
    static int busy;
    if (!hci_usb_conn_req_hook || busy) return;   /* no recursion from the hook's own pumps */
    h.ctx = u;
    h.ops = &usb_ops;
    busy = 1;
    g_ncreq = 0;
    for (i = 0; i < n; i++) hci_usb_conn_req_hook(h, g_creq[i], 12);
    hci_usb_conn_req_hook(h, NULL, 0);
    busy = 0;
}

/* #34: the system stack reads the same pipes, and every read we keep armed
 * takes packets it needs. When a device that is not ours calls in (a pad),
 * its Connection Request was already taken by us and cannot be handed back,
 * so we stop reading for a while: the pad's next page, its Link Key Request,
 * Connection Complete and HID data all reach the system. */

void hci_usb_yield(int ms)
{
    long until;
    if (g_open && g_open->external) return;   /* the adapter is not shared */
    until = now_ms() + (ms > 0 ? ms : 0);
    if (until > g_yield_until) g_yield_until = until;
    g_yield_until2 = g_yield_until;
    g_yields++;
    log_line("hci_usb: another device is calling the console - reads off for %d ms so the system answers it (#%lu)",
             ms, g_yields);
}

/* 1 while yielding: every read cancelled, nothing re-armed. */
static int yield_step(struct usb_hci *u)
{
    int k;
    if (u->external) return 0;
    if (now_ms() < g_yield_until) {
        if (!g_yielding) {
            g_yielding = 1;
            for (k = SLOT_EVT0; k < SLOT_OUT; k++) slot_abort(u, k);
            (void)reap(u);
        }
        return 1;
    }
    if (g_yielding) {
        g_yielding = 0;
        for (k = SLOT_EVT0; k < SLOT_OUT; k++)
            if (u->sl[k].open && !u->sl[k].busy) arm_read(u, k);
        log_line("hci_usb: reads back on");
    }
    return 0;
}

static int op_pump(void *self, int wait_ms)
{
    struct usb_hci *u = self;
    long until = now_ms() + (wait_ms > 0 ? wait_ms : 0);
    if (u->dead) return -1;
    /* Stop file / signal: report "transport gone" so every loop unwinds
     * to its cleanup path (links closed, USB released). */
    if (hb_stop_requested()) return -1;
    share_step(u);
    while (yield_step(u)) {
        long left;
        (void)reap(u);
        if (u->dead) return -1;
        if (u->evq.count || u->aclq.count) return 1;
        left = until - now_ms();
        if (left <= 0) return 0;
        usleep((useconds_t)(left > 50 ? 50 : left) * 1000);
        if (hb_stop_requested()) return -1;
    }
    for (;;) {
        struct pollfd pf;
        long left;
        int got = reap(u), k;
        creq_flush(u);
        share_step(u);
        if (!u->external && (g_yielding || now_ms() < g_yield_until))
            return got || u->evq.count || u->aclq.count;
        /* A read whose re-arm failed (EBUSY/transient error) would leave
         * the event or ACL pipe silent for good: re-arm idle readers. */
        for (k = SLOT_EVT0; k < SLOT_OUT; k++)
            if (u->sl[k].open && !u->sl[k].busy) {
                arm_read(u, k);
                if (u->sl[k].busy && !(u->n_rearm++ % 50))
                    log_line("hci_usb: re-armed idle %s read slot %d (%lu so far)",
                             k < SLOT_ACL0 ? "event" : "ACL", k, u->n_rearm);
            }
        tx_watchdog(u);
        tx_kick(u);
        if (u->dead) return -1;
        if (got || u->evq.count || u->aclq.count) return 1;
        left = until - now_ms();
        if (left <= 0) return 0;
        if (left > 50) left = 50;         /* keep the watchdog ticking */
        pf.fd = u->fd; pf.events = POLLIN | POLLOUT | POLLRDNORM; pf.revents = 0;
        if (poll(&pf, 1, (int)left) < 0 && errno != EINTR) { u->dead = 1; return -1; }
        if (pf.revents & (POLLHUP | POLLERR | POLLNVAL)) { u->dead = 1; return -1; }
    }
}

static int op_cmd(void *self, unsigned op, const void *args, int nargs)
{
    struct usb_hci *u = self;
    unsigned char pkt[3 + 255];
    struct usb_ctl_request rq;
    if (u->dead || nargs < 0 || nargs > 255) return 0;
    g_full_until = now_ms() + HB_FULL_MS;   /* #34: our command, its answers need every read */
    hcidbg_cmd(op, args, nargs);
    put16(pkt, op);
    pkt[2] = (unsigned char)nargs;
    if (nargs) memcpy(pkt + 3, args, (size_t)nargs);

    /* Setup stage per Vol 4 Part B 2.2: class, host-to-device, request 0. */
    memset(&rq, 0, sizeof rq);
    {
        unsigned char *setup = (unsigned char *)&rq.ucr_request;
        setup[0] = UT_WRITE_CLASS_DEVICE;            /* 0x20 */
        put16(setup + 4, (unsigned)u->ifc.number);   /* wIndex */
        put16(setup + 6, (unsigned)(3 + nargs));     /* wLength */
    }
    rq.ucr_data = pkt;
    if (ioctl(u->fd, USB_DO_REQUEST, &rq) < 0) {
        int e = errno;
        u->n_err++;
        /* Disconnect of a link that already went away often times out on
         * the control pipe; the controller is fine, so carry on. */
        if (op == OP_DISCONNECT && (e == EIO || e == ETIMEDOUT)) {
            log_line("hci_usb: disconnect request: %s (ignored)", strerror(e));
            return 1;
        }
        log_line("hci_usb: command 0x%04x failed: %s", op, strerror(e));
        if (e == ENXIO || e == ENODEV || e == EIO) u->dead = 1;
        return 0;
    }
    u->n_cmd++;
    return 1;
}

static int op_acl_send(void *self, const unsigned char *frame, int nbytes)
{
    struct usb_hci *u = self;
    if (u->dead || !frame || nbytes < 4 || nbytes > HCI_PKT_MAX) return 0;
    if (!ring_put_ex(&u->txq, frame, nbytes, 0)) {
        /* Full: the caller keeps the frame and tries again (btlink queue). */
        tx_kick(u);
        return 0;
    }
    tx_kick(u);
    return 1;
}

static int op_send_full(void *self)
{
    const struct usb_hci *u = self;
    return !u->dead && u->txq.count == RING_DEPTH;
}

static void op_diag(void *self)
{
    const struct usb_hci *u = self;
    log_line("hci_usb diag: %s if=%d evt=0x%02x in=0x%02x out=0x%02x spare=0x%02x tx=%s%s",
             u->node, u->ifc.number, u->ifc.evt_ep, u->ifc.in_ep, u->ifc.out_ep,
             u->ifc.spare_out_ep, u->tx_slot == SLOT_SPARE ? "spare" : "primary",
             u->dead ? " DEAD" : "");
    log_line("hci_usb diag: cmd=%lu evt=%lu acl_in=%lu acl_out=%lu err=%lu last=%d switch=%lu",
             u->n_cmd, u->n_evt, u->n_acl_in, u->n_acl_out, u->n_err,
             u->last_status, u->n_switch);
    log_line("hci_usb diag: queued evt=%u acl=%u tx=%u lost evt=%u acl=%u tx=%u",
             u->evq.count, u->aclq.count, u->txq.count,
             u->evq.overwritten, u->aclq.overwritten, u->txq.overwritten);
}


/* VID:PID of the controller hci_usb_open() picked (-1 until then). */
static int g_chip_vid = -1, g_chip_pid = -1;
/* After USB_FS_UNINIT on the console chip, give the USB stack a beat before
 * probing an external stick (Console → USB was racing the bus). */
static int g_settle_usb_ms;

static void op_close(void *self)
{
    struct usb_hci *u = self;
    struct usb_fs_uninit un;
    int i;
    if (!u) return;
    if (g_open == u) g_open = NULL;
    /* Leaving the console chip: drop MediaTek scan-pause and clear the
     * chip ids so /api/status does not keep advertising the old controller
     * while a USB reopen is still trying. */
    if (!u->external)
        g_settle_usb_ms = 750;
    hci_scan_pause_enable(0);
    hci_set_mediatek(0);
    g_chip_vid = g_chip_pid = -1;
    if (u->fd >= 0) {
        for (i = 0; i < SLOT_COUNT; i++) {
            struct usb_fs_close cl;
            slot_abort(u, i);
            if (!u->sl[i].open) continue;
            cl.ep_index = (uint8_t)i;
            (void)ioctl(u->fd, USB_FS_CLOSE, &cl);
        }
        memset(&un, 0, sizeof un);
        (void)ioctl(u->fd, USB_FS_UNINIT, &un);
        close(u->fd);
    }
    log_line("hci_usb: released %s", u->node);
    free(u);
}

static void release_at_exit(void)
{
    if (g_open) op_close(g_open);
}

static const hci_ops usb_ops = {
    .next_acl   = op_next_acl,
    .next_event = op_next_event,
    .pump       = op_pump,
    .cmd        = op_cmd,
    .acl_send   = op_acl_send,
    .diag       = op_diag,
    .close      = op_close,
    .send_full  = op_send_full,
};

/* ---- discovery ------------------------------------------------------------ */

static int read_config(int fd, uint8_t *buf, int cap)
{
    struct usb_gen_descriptor gd;
    memset(&gd, 0, sizeof gd);
    gd.ugd_data = buf;
    gd.ugd_maxlen = (uint16_t)cap;
    gd.ugd_config_index = 0;
    if (ioctl(fd, USB_GET_FULL_DESC, &gd) < 0) return 0;
    return gd.ugd_actlen;
}

/* Returns the number of Bluetooth HCI interfaces (e0/01/01, plus the
 * vendor-specific ff/01/01 layout) in the configuration, or -1 when the
 * descriptor could not be read. */
static int pick_endpoints(int fd, struct usbhci_iface *ifc, int external)
{
    static uint8_t cfg[1024];
    struct usbhci_iface found[USBHCI_MAX_IFACES];
    int n = read_config(fd, cfg, (int)sizeof cfg);
    int k = n > 0 ? usbhci_scan(cfg, n, found) : 0;

    memset(ifc, 0, sizeof *ifc);
    if (k > 0) *ifc = found[0];
    if (!ifc->evt_ep) { ifc->evt_ep = external ? EXT_EVT_EP : DEF_EVT_EP; ifc->evt_mps = DEF_MPS; }
    if (!ifc->in_ep)  { ifc->in_ep  = external ? EXT_ACLIN_EP : DEF_ACLIN_EP; ifc->in_mps = DEF_MPS; }
    if (!ifc->out_ep) { ifc->out_ep = external ? EXT_ACLOUT_EP : DEF_ACLOUT_EP; ifc->out_mps = DEF_MPS; }
    if (!ifc->evt_mps) ifc->evt_mps = DEF_MPS;
    if (!ifc->in_mps)  ifc->in_mps  = DEF_MPS;
    if (!ifc->out_mps) ifc->out_mps = DEF_MPS;
    if (k > 0 || n <= 0)
        log_line("hci_usb: %s (%d HCI iface), evt 0x%02x in 0x%02x out 0x%02x",
                 k > 0 ? "using descriptor" :
                 external ? "external fallback, no descriptor" : "fallback, no descriptor",
                 k, ifc->evt_ep, ifc->in_ep, ifc->out_ep);
    return n > 0 ? k : -1;
}

/* No readable configuration: only a device that says it is a wireless
 * controller (class e0) or comes from a known Bluetooth chip vendor. */
static int bt_by_device(int fd, int vid)
{
    struct usb_device_descriptor dd;
    memset(&dd, 0, sizeof dd);
    if (ioctl(fd, USB_GET_DEVICE_DESC, &dd) == 0 && dd.bDeviceClass == 0xE0) return 1;
    return btchip_vendor(vid) != NULL;
}

int hci_usb_chip(int *vid, int *pid)
{
    if (vid) *vid = g_chip_vid;
    if (pid) *pid = g_chip_pid;
    return g_chip_vid >= 0;
}

/* "1286:2059 \"product\" by \"vendor\"" for an open ugen fd (read-only
 * ioctls: nothing is sent to the device). vid/pid (may be NULL) get the
 * IDs, or -1 when the device descriptor cannot be read. */
static void device_id(int fd, char *out, size_t cap, int *vid, int *pid)
{
    struct usb_device_descriptor dd;
    struct usb_device_info di;
    int n = 0;

    memset(&dd, 0, sizeof dd);
    memset(&di, 0, sizeof di);
    if (vid) *vid = -1;
    if (pid) *pid = -1;
    if (ioctl(fd, USB_GET_DEVICE_DESC, &dd) == 0) {
        n = snprintf(out, cap, "%04x:%04x class %02x", UGETW(dd.idVendor),
                     UGETW(dd.idProduct), dd.bDeviceClass);
        if (vid) *vid = UGETW(dd.idVendor);
        if (pid) *pid = UGETW(dd.idProduct);
    } else
        n = snprintf(out, cap, "????:???? (device descriptor errno %d)", errno);
    if (n > 0 && (size_t)n < cap && ioctl(fd, USB_GET_DEVICEINFO, &di) == 0)
        snprintf(out + n, cap - (size_t)n, " \"%.40s\" by \"%.40s\"",
                 di.udi_product, di.udi_vendor);
}

/* 1 = opened. 0 = not usable (or not a Bluetooth controller at all).
 * -1 = a controller that is ours (internal or the requested adapter) but
 * whose transfers are still held, e.g. by an instance that is stopping. */
static int try_node(struct usb_hci *u, const char *path, int external)
{
    struct usb_fs_init in;
    char id[128], chip[64];
    int i, vid, pid, mtk, nbt, inited = 0, e;
    u->fd = open(path, O_RDWR);
    if (u->fd < 0) {
        log_line("hci_usb: open %s: errno %d", path, errno);
        return 0;
    }
    u->external = external;
    snprintf(u->node, sizeof u->node, "%s", path);
    device_id(u->fd, id, sizeof id, &vid, &pid);
    log_line("usb: %s is %s", path, id);
    if (vid == 0x054c && (pid == 0x0ce6 || pid == 0x0ecc)) {
        /* DualSense and the PS Link audio dongle: never a controller for us. */
        log_line("hci_usb: %s is a Sony gamepad/audio dongle, skipped", path);
        close(u->fd);
        u->fd = -1;
        return 0;
    }
    nbt = pick_endpoints(u->fd, &u->ifc, external);
    if (nbt == 0 || (nbt < 0 && !bt_by_device(u->fd, vid))) {
        /* Never treat a headset dongle, pad or anything else as a Bluetooth
         * controller (#25: the PS Link dongle 054c:0ce6 / 0ecc is audio). */
        log_line("hci_usb: %s is not a Bluetooth controller (no HCI interface), skipped", path);
        close(u->fd);
        u->fd = -1;
        return 0;
    }
    /* MediaTek (every Pro, some fat and Slim): its fixes only run there. */
    mtk = btchip_profile(vid, btchip_get_override()) == BTCHIP_PROFILE_MEDIATEK;
    log_line("hci_usb: chip profile %s%s", btchip_profile_name(mtk ? BTCHIP_PROFILE_MEDIATEK : BTCHIP_PROFILE_DEFAULT),
             btchip_get_override() >= 0 ? " (override from the chip file)" : "");
    if (mtk) {
        usbhci_pair_out_with_in(&u->ifc);
        log_line("hci_usb: MediaTek controller: ACL out 0x%02x%s", u->ifc.out_ep,
                 external ? "" : ", system scan paused during page/scan");
    }

    memset(&in, 0, sizeof in);
    in.pEndpoints = u->fsep;
    in.ep_index_max = SLOT_COUNT;
    if (ioctl(u->fd, USB_FS_INIT, &in) < 0) goto fail;
    inited = 1;

    for (i = 0; i < READS_EVT; i++)
        if (!slot_bind(u, SLOT_EVT0 + i, u->ifc.evt_ep)) goto fail;
    for (i = 0; i < READS_ACL; i++)
        if (!slot_bind(u, SLOT_ACL0 + i, u->ifc.in_ep)) goto fail;
    if (!slot_bind(u, SLOT_OUT, u->ifc.out_ep)) goto fail;
    if (u->ifc.spare_out_ep) (void)slot_bind(u, SLOT_SPARE, u->ifc.spare_out_ep);

    for (i = SLOT_EVT0; i < SLOT_OUT; i++) arm_read(u, i);
    u->tx_slot = SLOT_OUT;
    hb_txpath_init(&u->tp);
    hci_scan_pause_enable(mtk && !external);
    hci_set_mediatek(mtk);
    log_line("hci_usb: opened %s%s (%d event / %d ACL reads in flight)", path,
             external ? " (USB adapter)" : " (console chip)", READS_EVT, READS_ACL);
    diag_set("bt controller", "%s %s%s; HCI iface %d evt 0x%02x in 0x%02x out 0x%02x", path, id,
             external ? " (USB adapter)" : " (console chip)",
             u->ifc.number, u->ifc.evt_ep, u->ifc.in_ep, u->ifc.out_ep);
    g_chip_vid = vid;
    g_chip_pid = pid;
    btchip_describe(vid, pid, chip, (int)sizeof chip);
    diag_set("bt chip", "%s", chip[0] ? chip : "unknown (no device descriptor)");
    log_line("hci_usb: usb device %s", chip[0] ? chip : "unknown");
    if (external) {
        if (btchip_vendor(vid))
            log_line("hci_usb: %s USB stick, chip family decided from the HCI identity",
                     btchip_vendor(vid));
        else if (nbt > 0)
            log_line("hci_usb: generic BT HCI interface (e0/01/01 or ff/01/01), plain HCI");
    }
    return 1;
fail:
    e = errno;
    log_line("hci_usb: %s unusable: %s", path, strerror(e));
    diag_set("bt controller", "%s %s unusable (errno %d)", path, id, e);
    /* Give back what was taken, so a retry starts from nothing. */
    for (i = 0; i < SLOT_COUNT; i++) {
        struct usb_fs_close cl;
        if (!u->sl[i].open) continue;
        cl.ep_index = (uint8_t)i;
        (void)ioctl(u->fd, USB_FS_CLOSE, &cl);
    }
    if (inited) {
        struct usb_fs_uninit un;
        memset(&un, 0, sizeof un);
        (void)ioctl(u->fd, USB_FS_UNINIT, &un);
    }
    close(u->fd);
    u->fd = -1;
    memset(u->sl, 0, sizeof u->sl);
    memset(u->fsep, 0, sizeof u->fsep);
    return (e == ENOMEM || e == EBUSY) ? -1 : 0;
}

/* A second copy started right after the first one was told to stop: the
 * old one may still hold the controller's transfer slots for a moment. */
#define HCI_BUSY_RETRY_MS 8000
#define HB_INTERNAL_NODE  "/dev/ugen0.2"
#define HCI_MAX_NODES     24

/* Defined with the diagnostics survey below. */
static int list_ugen(char names[][32], int max);

/* Which controller the user asked for (see adapter_pref.h). */
enum { SEL_AUTO = HB_SEL_AUTO, SEL_INTERNAL = HB_SEL_INTERNAL,
       SEL_USB = HB_SEL_USB, SEL_NODE = HB_SEL_NODE };

static int is_internal_node(const char *path)
{
    return !strcmp(path, HB_INTERNAL_NODE);
}

/* Root hubs are ugenX.1 only (not ugenX.11 / ugenX.21). */
static int is_root_hub(const char *path)
{
    size_t n = strlen(path);
    /* Exact suffix ".1" (ugenX.1). ugenX.11 ends in "11", not ".1". */
    return n >= 2 && path[n - 2] == '.' && path[n - 1] == '1';
}

static void settle_usb_if_needed(void)
{
    int ms = g_settle_usb_ms;
    if (ms <= 0) return;
    g_settle_usb_ms = 0;
    log_line("hci_usb: waiting %d ms after releasing the console chip before USB probe", ms);
    usleep(ms * 1000);
}

static void sort_nodes(char names[][32], int n)
{
    int i, j;
    for (i = 1; i < n; i++)
        for (j = i; j > 0 && strcmp(names[j - 1], names[j]) > 0; j--) {
            char t[32];
            memcpy(t, names[j], sizeof t);
            memcpy(names[j], names[j - 1], sizeof t);
            memcpy(names[j - 1], t, sizeof t);
        }
}

int hci_usb_open(hci_t *out)
{
    static const char *const fallback[] = {
        "/dev/ugen0.3", "/dev/ugen0.4", "/dev/ugen1.2", "/dev/ugen1.3",
        "/dev/ugen1.4", "/dev/ugen2.2", "/dev/ugen2.3",
    };
    char choice[32] = "";
    int sel = hb_adapter_selection(choice, (int)sizeof choice);
    struct usb_hci *u;
    long until = now_ms() + HCI_BUSY_RETRY_MS;
    int tries = 0;

    if (!out) return 0;
    memset(out, 0, sizeof *out);
    u = calloc(1, sizeof *u);
    if (!u) return 0;
    u->fd = -1;
    log_line("hci_usb: controller selection: %s%s%s",
             sel == SEL_INTERNAL ? "internal" : sel == SEL_USB ? "usb" : sel == SEL_NODE ? "node " : "auto",
             sel == SEL_NODE ? choice : "", sel == SEL_AUTO ? " (Realtek USB first)" : "");
    for (;;) {
        int busy = 0, found = 0;

        if (sel == SEL_INTERNAL) {
            int r = try_node(u, HB_INTERNAL_NODE, 0);
            if (r == 1) found = 1;
            else if (r < 0) busy = 1;
        } else if (sel == SEL_NODE) {
            /* Explicit ugen is external unless it is the console chip.
             * Wait out the console-chip release: skipping this raced the bus
             * when Settings picked Realtek/CSR right after Auto/Console. */
            int r;
            settle_usb_if_needed();
            r = try_node(u, choice, !is_internal_node(choice));
            if (r == 1) found = 1;
            else if (r < 0) busy = 1;
        } else {
            char names[HCI_MAX_NODES][32];
            struct hci_usb_adapter ads[HCI_MAX_NODES];
            int n, i, na;

            settle_usb_if_needed();
            /* Prefer real BT sticks from a read-only probe (hubs / pads skipped).
             * Auto must open Realtek or CSR when one is present, not fall through
             * to the console chip after wasting tries on non-BT ugen nodes. */
            na = hci_usb_list_adapters(ads, HCI_MAX_NODES);
            /* Auto: Realtek first, then other USB sticks, CSR last. */
            for (i = 0; i < na; i++) {
                int j, best = i, ri, rj;
                for (j = i + 1; j < na; j++) {
                    ri = ads[best].internal ? 100 : ((ads[best].vid & 0xffff) == 0x0bda ? 0 :
                         (ads[best].vid & 0xffff) == 0x0a12 ? 50 : 10);
                    rj = ads[j].internal ? 100 : ((ads[j].vid & 0xffff) == 0x0bda ? 0 :
                         (ads[j].vid & 0xffff) == 0x0a12 ? 50 : 10);
                    if (rj < ri) best = j;
                }
                if (best != i) {
                    struct hci_usb_adapter tmp = ads[i];
                    ads[i] = ads[best];
                    ads[best] = tmp;
                }
            }
            for (i = 0; i < na; i++) {
                int r;
                if (ads[i].internal) continue;
                r = try_node(u, ads[i].path, 1);
                if (r == 1) { found = 1; break; }
                if (r < 0) {
                    busy = 1;
                    log_line("hci_usb: %s busy/held, trying the next USB adapter", ads[i].path);
                    continue;
                }
            }
            if (!found) {
                n = list_ugen(names, HCI_MAX_NODES);
                if (!n) {
                    for (i = 0; i < (int)(sizeof fallback / sizeof fallback[0]) && n < HCI_MAX_NODES; i++)
                        snprintf(names[n++], sizeof names[0], "%s", fallback[i]);
                }
                sort_nodes(names, n);
                /* One busy/ENOMEM node must not stop the scan. */
                for (i = 0; i < n; i++) {
                    int r;
                    if (is_internal_node(names[i]) || is_root_hub(names[i])) continue;
                    r = try_node(u, names[i], 1);
                    if (r == 1) { found = 1; break; }
                    if (r < 0) {
                        busy = 1;
                        log_line("hci_usb: %s busy/held, trying the next USB node", names[i]);
                        continue;
                    }
                }
            }
            if (!found && sel == SEL_USB)
                log_line("hci_usb: no USB Bluetooth adapter opened%s",
                         busy ? " (at least one node was busy)" : "");
            if (!found && !busy && sel == SEL_AUTO) {
                int r = try_node(u, HB_INTERNAL_NODE, 0);
                if (r == 1) found = 1;
                else if (r < 0) busy = 1;
            }
        }
        if (found) {
            static int hooked;
            out->ctx = u;
            out->ops = &usb_ops;
            g_open = u;
            if (!hooked) { atexit(release_at_exit); hooked = 1; }
            if (tries) log_line("hci_usb: controller free after %d retries", tries);
            return 1;
        }
        if (!busy || now_ms() >= until || hb_stop_requested()) break;
        if (!tries) log_line("hci_usb: controller still held (another copy closing?), retrying for %d s",
                             HCI_BUSY_RETRY_MS / 1000);
        tries++;
        usleep(500 * 1000);
    }
    free(u);
    diag_set("bt controller", sel == SEL_INTERNAL || (sel == SEL_AUTO && !tries)
             ? "NOT FOUND: the console Bluetooth controller could not be opened"
             : "NOT FOUND: no usable Bluetooth USB adapter or console controller");
    return 0;
}

int hci_usb_is_external(void)
{
    return g_open ? g_open->external : 0;
}

const char *hci_usb_node(void)
{
    return g_open ? g_open->node : "";
}

/* ---- diagnostics: list every ugen device ---------------------------------- */

static void survey_one(const char *path, int *count)
{
    static uint8_t cfg[1024];
    char id[128], desc[DIAG_VAL_MAX - 160], key[40];
    struct usb_gen_descriptor gd;
    int fd = open(path, O_RDONLY), n;

    if (fd < 0) fd = open(path, O_RDWR);
    snprintf(key, sizeof key, "usb %s", path);
    if (fd < 0) {
        log_line("usb: %s: open errno %d", path, errno);
        diag_set(key, "cannot open (errno %d)", errno);
        (*count)++;
        return;
    }
    device_id(fd, id, sizeof id, NULL, NULL);
    memset(&gd, 0, sizeof gd);
    gd.ugd_data = cfg;
    gd.ugd_maxlen = (uint16_t)sizeof cfg;
    gd.ugd_config_index = 0xFF;                 /* the current configuration */
    n = ioctl(fd, USB_GET_FULL_DESC, &gd) == 0 ? gd.ugd_actlen : 0;
    if (n > (int)sizeof cfg) n = (int)sizeof cfg;
    if (n > 0) usbhci_describe(cfg, n, desc, sizeof desc);
    else snprintf(desc, sizeof desc, "configuration descriptor unavailable (errno %d)", errno);
    close(fd);
    log_line("usb: %s is %s: %s", path, id, desc);
    diag_set(key, "%s: %s", id, desc);
    (*count)++;
}

/* opendir/readdir/closedir were not imported by 1.0.2. Every import is
 * bound by the payload runtime before main() runs, and one that does not
 * bind ends the payload silently (no notification, no log). So these are
 * looked up here, at run time, and the survey falls back to known node
 * names when they are missing. */
typedef DIR *(*opendir_fn)(const char *);
typedef struct dirent *(*readdir_fn)(DIR *);
typedef int (*closedir_fn)(DIR *);

static intptr_t libc_sym(const char *name)
{
    static const char *const libs[] = { "libSceLibcInternal.sprx", "libc.sprx" };
    size_t i;

    for (i = 0; i < sizeof libs / sizeof libs[0]; i++) {
        uint32_t h = 0;
        intptr_t a;
        if (kernel_dynlib_handle(-1, libs[i], &h) != 0 || !h) continue;
        if ((a = kernel_dynlib_dlsym(-1, h, name))) return a;
    }
    return 0;
}

static int list_ugen(char names[][32], int max)
{
    opendir_fn od = (opendir_fn)libc_sym("opendir");
    readdir_fn rd = (readdir_fn)libc_sym("readdir");
    closedir_fn cd = (closedir_fn)libc_sym("closedir");
    struct dirent *e;
    DIR *dir;
    int n = 0;

    if (!od || !rd || !cd) {
        log_line("usb: directory listing unavailable (opendir %p readdir %p closedir %p)",
                 (void *)od, (void *)rd, (void *)cd);
        return 0;
    }
    if (!(dir = od("/dev"))) return 0;
    while ((e = rd(dir)) && n < max)
        if (!strncmp(e->d_name, "ugen", 4))
            snprintf(names[n++], 32, "/dev/%.24s", e->d_name);
    cd(dir);
    return n;
}


/* 1 when the USB device is a hub (class 0x09). Root hubs and external
 * hub dongles must never appear as Bluetooth adapter picks. */
static int is_usb_hub_fd(int fd)
{
    struct usb_device_descriptor dd;
    memset(&dd, 0, sizeof dd);
    if (ioctl(fd, USB_GET_DEVICE_DESC, &dd) != 0) return 0;
    return dd.bDeviceClass == 0x09;
}

/* Read-only: 1 if path is a Bluetooth HCI controller (not a hub / pad). */
static int probe_bt_adapter(const char *path, int *vid, int *pid)
{
    static uint8_t cfg[1024];
    struct usbhci_iface found[USBHCI_MAX_IFACES];
    char id[128];
    int fd, n, k, v = -1, p = -1;

    if (vid) *vid = -1;
    if (pid) *pid = -1;

    /* Already claimed by us: trust the open chip ids (do not re-open). */
    if (g_open && g_open->node[0] && !strcmp(g_open->node, path) && g_chip_vid >= 0) {
        if (vid) *vid = g_chip_vid;
        if (pid) *pid = g_chip_pid;
        return 1;
    }

    fd = open(path, O_RDONLY);
    if (fd < 0) fd = open(path, O_RDWR);
    if (fd < 0) return 0;

    device_id(fd, id, sizeof id, &v, &p);
    if (vid) *vid = v;
    if (pid) *pid = p;

    /* DualSense / PS Link audio: never a controller for us. */
    if (v == 0x054c && (p == 0x0ce6 || p == 0x0ecc)) {
        close(fd);
        return 0;
    }

    n = read_config(fd, cfg, (int)sizeof cfg);
    k = n > 0 ? usbhci_scan(cfg, n, found) : 0;
    /* Pure hubs (class 0x09, no HCI iface) stay out of the picker. A stick
     * behind a hub is a separate ugen with a real HCI iface — keep it. */
    if (is_usb_hub_fd(fd) && k <= 0) {
        close(fd);
        return 0;
    }
    if (k > 0) {
        close(fd);
        return 1;
    }
    /* No readable config: only accept a known BT vendor or class e0. */
    if (n <= 0 && bt_by_device(fd, v)) {
        close(fd);
        return 1;
    }
    close(fd);
    return 0;
}

static void adapter_base_label(struct hci_usb_adapter *a)
{
    const char *v;
    if (a->internal) {
        snprintf(a->label, sizeof a->label, "Console chip");
        return;
    }
    v = btchip_vendor(a->vid);
    if (v) snprintf(a->label, sizeof a->label, "%s", v);
    else snprintf(a->label, sizeof a->label, "USB HCI");
}

/* First Realtek stays "Realtek"; a second becomes "Realtek 2". */
static void adapter_dedupe_labels(struct hci_usb_adapter *a, int n)
{
    char base[HCI_MAX_NODES][24];
    int i, j, total, ord;

    for (i = 0; i < n; i++) {
        adapter_base_label(&a[i]);
        snprintf(base[i], sizeof base[i], "%s", a[i].label);
    }
    for (i = 0; i < n; i++) {
        if (a[i].internal) continue;
        total = 0;
        ord = 0;
        for (j = 0; j < n; j++) {
            if (a[j].internal) continue;
            if (strcmp(base[j], base[i])) continue;
            total++;
            if (j <= i) ord++;
        }
        if (total > 1 && ord > 1)
            snprintf(a[i].label, sizeof a[i].label, "%s %d", base[i], ord);
    }
}

/* Candidate Bluetooth nodes for Settings: every ugen except root hubs.
 * Prefer hci_usb_list_adapters() for the picker (BT-only + chip labels). */
int hci_usb_list_nodes(char names[][32], int max)
{
    char all[HCI_MAX_NODES][32];
    int n = list_ugen(all, HCI_MAX_NODES), i, outn = 0;

    if (!n) {
        static const char *const fallback[] = {
            "/dev/ugen0.2", "/dev/ugen0.3", "/dev/ugen1.2", "/dev/ugen1.3",
            "/dev/ugen2.2", "/dev/ugen2.3",
        };
        for (i = 0; i < (int)(sizeof fallback / sizeof fallback[0]) && n < HCI_MAX_NODES; i++)
            snprintf(all[n++], sizeof all[0], "%s", fallback[i]);
    }
    sort_nodes(all, n);
    for (i = 0; i < n && outn < max; i++) {
        if (is_root_hub(all[i])) continue;
        snprintf(names[outn++], 32, "%s", all[i]);
    }
    return outn;
}

int hci_usb_list_adapters(struct hci_usb_adapter *out, int max)
{
    char all[HCI_MAX_NODES][32];
    int n = list_ugen(all, HCI_MAX_NODES), i, outn = 0;

    if (!out || max < 1) return 0;
    if (!n) {
        static const char *const fallback[] = {
            "/dev/ugen0.2", "/dev/ugen0.3", "/dev/ugen1.2", "/dev/ugen1.3",
            "/dev/ugen2.2", "/dev/ugen2.3",
        };
        for (i = 0; i < (int)(sizeof fallback / sizeof fallback[0]) && n < HCI_MAX_NODES; i++)
            snprintf(all[n++], sizeof all[0], "%s", fallback[i]);
    }
    sort_nodes(all, n);
    for (i = 0; i < n && outn < max; i++) {
        int vid = -1, pid = -1;
        if (is_root_hub(all[i])) continue;
        if (!probe_bt_adapter(all[i], &vid, &pid)) continue;
        memset(&out[outn], 0, sizeof out[outn]);
        snprintf(out[outn].path, sizeof out[outn].path, "%s", all[i]);
        out[outn].vid = vid;
        out[outn].pid = pid;
        out[outn].internal = is_internal_node(all[i]);
        outn++;
    }
    adapter_dedupe_labels(out, outn);
    return outn;
}


/* USB Audio Class interface = 0x01. Also accept known sinks by VID/PID. */
static int cfg_has_audio(const uint8_t *d, int len)
{
    int pos = 0;
    while (pos + 9 <= len) {
        int blen = d[pos];
        int type = d[pos + 1];
        if (blen < 2 || pos + blen > len) break;
        if (type == 4 && blen >= 9) {
            /* bInterfaceClass */
            if (d[pos + 5] == 0x01) return 1;
        }
        pos += blen;
    }
    return 0;
}

/* DualSense / Edge controllers — never treat as USB headphones. */
static int is_dualsense(int vid, int pid)
{
    return vid == 0x054c && (pid == 0x0ce6 || pid == 0x0df2 || pid == 0x0ecc);
}

void hci_usb_audio_scan(int *sony, char *sony_name, int sony_cap,
                        int *esp, char *esp_name, int esp_cap)
{
    char names[24][32];
    int n, i;

    if (sony) *sony = 0;
    if (esp) *esp = 0;
    if (sony_name && sony_cap > 0) sony_name[0] = 0;
    if (esp_name && esp_cap > 0) esp_name[0] = 0;

    n = list_ugen(names, 24);
    for (i = 0; i < n; i++) {
        uint8_t cfg[1024];        /* local: callers run on more than one thread */
        char id[128], prod[80];
        struct usb_device_info di;
        int fd, vid = -1, pid = -1, nc, audio, is_esp, is_sony;
        if (is_root_hub(names[i])) continue;
        fd = open(names[i], O_RDONLY);
        if (fd < 0) fd = open(names[i], O_RDWR);
        if (fd < 0) continue;
        device_id(fd, id, sizeof id, &vid, &pid);
        if (is_usb_hub_fd(fd)) { close(fd); continue; }
        if (is_dualsense(vid, pid)) { close(fd); continue; }
        nc = read_config(fd, cfg, (int)sizeof cfg);
        is_esp = (vid == 0x303A);
        audio = (nc > 0 && cfg_has_audio(cfg, nc)) || is_esp;
        is_sony = (!is_esp && vid == 0x054c && audio);
        if (!audio) { close(fd); continue; }
        prod[0] = 0;
        memset(&di, 0, sizeof di);
        if (ioctl(fd, USB_GET_DEVICEINFO, &di) == 0 && di.udi_product[0])
            snprintf(prod, sizeof prod, "%.40s", di.udi_product);
        else if (is_esp)
            snprintf(prod, sizeof prod, "PS5 Audio Sink");
        else if (is_sony)
            snprintf(prod, sizeof prod, "Sony USB Headphones");
        else
            snprintf(prod, sizeof prod, "%04x:%04x", vid & 0xffff, pid & 0xffff);
        if (is_esp && esp) {
            *esp = 1;
            if (esp_name && esp_cap > 0 && !esp_name[0])
                snprintf(esp_name, (size_t)esp_cap, "%s", prod);
        } else if (is_sony && sony) {
            *sony = 1;
            if (sony_name && sony_cap > 0 && !sony_name[0])
                snprintf(sony_name, (size_t)sony_cap, "%s", prod);
        }
        close(fd);
    }
}

unsigned hci_usb_node_sig(void)
{
    char names[24][32];
    unsigned h = 2166136261u;
    int n = list_ugen(names, 24), i, k;
    for (i = 0; i < n; i++)
        for (k = 0; names[i][k]; k++) h = (h ^ (unsigned char)names[i][k]) * 16777619u;
    return h ^ (unsigned)n;
}

int hci_usb_audio_present(char *name, int name_cap)
{
    int sony = 0, esp = 0;
    char sn[48], en[48];
    sn[0] = en[0] = 0;
    hci_usb_audio_scan(&sony, sn, (int)sizeof sn, &esp, en, (int)sizeof en);
    if (name && name_cap > 0) {
        name[0] = 0;
        if (sony && sn[0]) snprintf(name, (size_t)name_cap, "%s", sn);
        else if (esp && en[0]) snprintf(name, (size_t)name_cap, "%s", en);
        else if (sony || esp) snprintf(name, (size_t)name_cap, "USB Headphones");
    }
    return sony || esp;
}

int hci_usb_survey(void)
{
    static const char *const fallback[] = {
        "/dev/ugen0.1", "/dev/ugen0.2", "/dev/ugen0.3", "/dev/ugen1.1", "/dev/ugen1.2",
    };
    char names[24][32];
    int n = list_ugen(names, 24), count = 0, i, j;

    if (!n) {
        log_line("usb: no ugen entries listed in /dev (errno %d); trying known names", errno);
        for (i = 0; i < (int)(sizeof fallback / sizeof fallback[0]); i++)
            snprintf(names[n++], sizeof names[0], "%s", fallback[i]);
    }
    for (i = 1; i < n; i++)                       /* sort: stable report order */
        for (j = i; j > 0 && strcmp(names[j - 1], names[j]) > 0; j--) {
            char t[32];
            memcpy(t, names[j], sizeof t);
            memcpy(names[j], names[j - 1], sizeof t);
            memcpy(names[j - 1], t, sizeof t);
        }
    for (i = 0; i < n; i++) survey_one(names[i], &count);
    diag_set("usb devices", "%d ugen node(s)", count);
    return count;
}

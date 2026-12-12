/* uaudio_tap.c - USB headset stream capture from the kernel sound buffer.
 *
 * uaudio0 softc -> uaudio_chan {buf, start, end, cur} -> pcm_channel
 * (bufhard at +0x50, bufsoft at +0x58). bufhard is only a 4 ms ring, so the
 * soft buffer is used: a larger ring plus a byte counter that only grows.
 * Field offsets were checked on 10.20 and are validated at open time
 * (48000 Hz, 4 bytes per frame, back pointer to the channel).
 * Developed by X-F1REBALL-X. */
#include "uaudio_tap.h"
#include "klock.h"
#include "log.h"
#include "util.h"

#include <ps5/kernel.h>

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern int kernel_proc_getpaddr(int pid, unsigned long va,
                                unsigned long *pa, unsigned long *plen);

#define KBASE       0xffff800000000000ULL

/* FreeBSD struct device / devclass */
#define D_DEVLINK   0x18
#define D_DEVCLASS  0x48
#define D_NAMEUNIT  0x58
#define D_SOFTC     0x88
#define C_NAME      0x28

/* pcm_channel */
#define PC_BUFHARD  0x50
#define PC_BUFSOFT  0x58

/* snd_dbuf */
#define DB_BUF      0x08
#define DB_BUFSIZE  0x24
#define DB_TOTAL    0x40
#define DB_SPD      0x5c
#define DB_BPS      0x64
#define DB_CHANNEL  0xe8
#define DB_HDR      0xf0

#define SC_SCAN     0x400
#define MIN_FRAMES  256
#define WAIT_MS     40
#define STALL_MS    1000
#define CHECK_MS    500
#define POLL_US     1500
#define RING_SIZE   0x10000            /* power of two */
#define MAX_LAG     7680               /* 40 ms at 192 B/ms */

struct uaudio_tap {
    uint64_t dev;
    uint64_t sc;
    uint64_t pcm;
    uint64_t db;
    uint64_t buf;
    uint32_t bufsize;
    uint64_t last;
    long     last_move_ms;
    long     last_check_ms;
    uint64_t overruns;
    uint64_t races;
    uint64_t reads;
    uint64_t fails;
    int      primed;
    volatile int dead;
    volatile int stop;
    pthread_t thr;
    int      thr_up;
    uint8_t *tmp;
    uint8_t *rbuf;
    uint8_t *ring;
    uint64_t wr;                    /* bytes ever written to the ring */
    uint64_t rd;                    /* bytes ever read from it */
    uint64_t lag_drops;
};

static pthread_mutex_t g_ring_mu = PTHREAD_MUTEX_INITIALIZER;

static void *reader_main(void *arg);

static int is_kva(uint64_t v)
{
    return v >= KBASE && v < 0xffffffffffff0000ULL;
}

static int kread(uint64_t va, void *dst, size_t len)
{
    uint8_t *p = dst;

    if (va < KBASE || va + len < va)
        return -1;
    while (len) {
        unsigned long pa = 0, plen = 0;
        size_t n = 0x1000 - (size_t)(va & 0xfff);

        if (n > len)
            n = len;
        if (kernel_proc_getpaddr(0, va, &pa, &plen) || !plen)
            return -1;
        if (kernel_copyout((intptr_t)va, p, n))
            return -1;
        va += n;
        p += n;
        len -= n;
    }
    return 0;
}

static int kread64(uint64_t va, uint64_t *out)
{
    return kread(va, out, 8);
}

/* Steady-state read of memory that was already checked with kread() at open
 * and again in still_valid(): straight kernel_copyout, no page walk. */
static int kread_fast(uint64_t va, void *dst, size_t len, int *rc, int *err)
{
    errno = 0;
    *rc = kernel_copyout((intptr_t)va, dst, len);
    *err = errno;
    return *rc ? -1 : 0;
}

/* Every page of [va, va+len) is mapped. */
static int pages_ok(uint64_t va, size_t len)
{
    uint64_t p = va & ~0xfffULL, end = va + len;

    for (; p < end; p += 0x1000) {
        unsigned long pa = 0, plen = 0;

        if (kernel_proc_getpaddr(0, p < va ? va : p, &pa, &plen) || !plen)
            return 0;
    }
    return 1;
}

/* Short kernel string: one read up to the page end, byte reads only if
 * that fails. */
static int kstr(uint64_t va, char *out, size_t cap)
{
    size_t n = cap - 1, room = 0x1000 - (size_t)(va & 0xfff), i;

    if (n > room)
        n = room;
    if (kread(va, out, n) == 0) {
        out[n] = 0;
        return 0;
    }
    for (i = 0; i + 1 < cap; i++) {
        if (kread(va + i, out + i, 1))
            return -1;
        if (!out[i])
            return 0;
    }
    out[cap - 1] = 0;
    return 0;
}

static uint64_t find_uaudio(uint64_t *dev_out)
{
    uint64_t dev = 0;
    int i;

    if (kread64((uint64_t)KERNEL_ADDRESS_BUS_DATA_DEVICES, &dev))
        return 0;
    for (i = 0; dev && i < 4096; i++) {
        uint64_t dc = 0, sc = 0, nu = 0, dn = 0;
        char name[32] = "", cls[32] = "";

        if (kread64(dev + D_DEVCLASS, &dc) ||
            kread64(dev + D_NAMEUNIT, &nu) ||
            kread64(dev + D_SOFTC, &sc))
            return 0;
        if (nu)
            kstr(nu, name, sizeof(name));
        if (dc && !kread64(dc + C_NAME, &dn) && dn)
            kstr(dn, cls, sizeof(cls));
        if ((!strcmp(name, "uaudio0") || !strcmp(cls, "uaudio")) && is_kva(sc)) {
            *dev_out = dev;
            return sc;
        }
        if (kread64(dev + D_DEVLINK, &dev))
            return 0;
    }
    return 0;
}

/* Check the snd_dbuf at db: 48 kHz, 4 bytes per frame, sane size, heap or
 * DMAP buffer, and pointing back at pcm. */
static int check_dbuf(uint64_t db, uint64_t pcm, uint64_t *buf, uint32_t *size)
{
    uint8_t h[DB_HDR];
    uint64_t b, ch;
    uint32_t sz, spd, bps;

    if (kread(db, h, sizeof(h)))
        return -1;
    memcpy(&b, h + DB_BUF, 8);
    memcpy(&sz, h + DB_BUFSIZE, 4);
    memcpy(&spd, h + DB_SPD, 4);
    memcpy(&bps, h + DB_BPS, 4);
    memcpy(&ch, h + DB_CHANNEL, 8);
    if (!is_kva(b) || sz < 512 || sz > 65536 || (sz & 3) ||
        spd != 48000 || bps != 4 || ch != pcm)
        return -1;
    *buf = b;
    *size = sz;
    return 0;
}

static uaudio_tap *open_locked(void)
{
    uint64_t q[SC_SCAN / 8], dev = 0, sc, buf = 0, t0 = 0, t1 = 0;
    uint32_t size = 0;
    uaudio_tap *t;
    size_t i, k;

    sc = find_uaudio(&dev);
    if (!sc) {
        log_line("uaudio: no uaudio0");
        return NULL;
    }
    if (kread(sc, q, sizeof(q))) {
        log_line("uaudio: softc %#llx not readable", (unsigned long long)sc);
        return NULL;
    }
    /* {buf, start, end, cur} of a channel, then any pointer in the softc
     * whose bufhard starts at that buf is the pcm channel. */
    for (i = 0; i + 4 <= SC_SCAN / 8; i++) {
        uint64_t cb = q[i], len = q[i + 2] - q[i];

        if (!is_kva(cb) || q[i + 2] <= cb || len < 0x40 || len > 0x10000)
            continue;
        if (q[i + 1] < cb || q[i + 1] > q[i + 2] ||
            q[i + 3] < cb || q[i + 3] > q[i + 2])
            continue;
        for (k = 0; k < SC_SCAN / 8; k++) {
            uint64_t pc = q[k], hard = 0, soft = 0, hb = 0;

            if (!is_kva(pc) || pc == sc)
                continue;
            if (kread64(pc + PC_BUFHARD, &hard) || !is_kva(hard) ||
                kread64(pc + PC_BUFSOFT, &soft) || !is_kva(soft) ||
                kread64(hard + DB_BUF, &hb) || hb != cb)
                continue;
            if (check_dbuf(soft, pc, &buf, &size))
                continue;
            if (kread64(soft + DB_TOTAL, &t0) || !pages_ok(buf, size))
                continue;
            hb_kunlock();
            usleep(30000);
            hb_klock();
            if (kread64(soft + DB_TOTAL, &t1) || t1 <= t0) {
                log_line("uaudio: bufsoft found but not running");
                return NULL;
            }
            t = calloc(1, sizeof(*t));
            if (!t)
                return NULL;
            t->tmp = malloc(size);
            t->rbuf = malloc(size);
            t->ring = malloc(RING_SIZE);
            if (!t->tmp || !t->rbuf || !t->ring) {
                free(t->tmp);
                free(t->rbuf);
                free(t->ring);
                free(t);
                return NULL;
            }
            t->dev = dev;
            t->sc = sc;
            t->pcm = pc;
            t->db = soft;
            t->buf = buf;
            t->bufsize = size;
            t->last = t1 & ~3ULL;
            t->primed = 0;
            t->last_move_ms = now_ms();
            t->last_check_ms = t->last_move_ms;
            log_line("uaudio: bufsoft %#llx buf=%#llx size=%u (softc+%#zx chan, pcm softc+%#zx)",
                     (unsigned long long)soft, (unsigned long long)buf, size,
                     i * 8, k * 8);
            return t;
        }
    }
    log_line("uaudio: uaudio0 present, no usable bufsoft");
    return NULL;
}

int uaudio_tap_probe(uint64_t *db, uint64_t *total)
{
    uint64_t q[SC_SCAN / 8], dev = 0, sc, buf = 0;
    uint32_t size = 0;
    size_t i, k;
    int found = 0;

    hb_klock();
    sc = find_uaudio(&dev);
    if (sc && !kread(sc, q, sizeof(q))) {
        for (i = 0; !found && i + 4 <= SC_SCAN / 8; i++) {
            uint64_t cb = q[i], len = q[i + 2] - q[i];

            if (!is_kva(cb) || q[i + 2] <= cb || len < 0x40 || len > 0x10000)
                continue;
            if (q[i + 1] < cb || q[i + 1] > q[i + 2] ||
                q[i + 3] < cb || q[i + 3] > q[i + 2])
                continue;
            for (k = 0; k < SC_SCAN / 8; k++) {
                uint64_t pc = q[k], hard = 0, soft = 0, hb = 0;

                if (!is_kva(pc) || pc == sc)
                    continue;
                if (kread64(pc + PC_BUFHARD, &hard) || !is_kva(hard) ||
                    kread64(pc + PC_BUFSOFT, &soft) || !is_kva(soft) ||
                    kread64(hard + DB_BUF, &hb) || hb != cb)
                    continue;
                if (check_dbuf(soft, pc, &buf, &size))
                    continue;
                if (kread64(soft + DB_TOTAL, total))
                    continue;
                *db = soft;
                found = 1;
                break;
            }
        }
    }
    hb_kunlock();
    return found;
}

uaudio_tap *uaudio_tap_open(void)
{
    uaudio_tap *t;

    hb_klock();
    t = open_locked();
    hb_kunlock();
    if (t && pthread_create(&t->thr, NULL, reader_main, t) != 0) {
        log_line("uaudio: reader thread did not start");
        free(t->tmp);
        free(t->rbuf);
        free(t->ring);
        free(t);
        return NULL;
    }
    if (t)
        t->thr_up = 1;
    return t;
}

void uaudio_tap_close(uaudio_tap *t)
{
    if (!t)
        return;
    t->stop = 1;
    if (t->thr_up)
        pthread_join(t->thr, NULL);
    log_line("uaudio: close (reads %llu, overruns %llu, races %llu, lag drops %llu)",
             (unsigned long long)t->reads, (unsigned long long)t->overruns,
             (unsigned long long)t->races, (unsigned long long)t->lag_drops);
    free(t->tmp);
    free(t->rbuf);
    free(t->ring);
    free(t);
}

/* Still the same device and buffer? Cheap enough to run twice a second. */
static int still_valid(uaudio_tap *t)
{
    uint64_t sc = 0, nu = 0, buf = 0;
    uint32_t size = 0;
    char name[16];

    if (kread64(t->dev + D_SOFTC, &sc) || sc != t->sc)
        return 0;
    if (kread64(t->dev + D_NAMEUNIT, &nu) || !nu || kstr(nu, name, sizeof(name)) ||
        strncmp(name, "uaudio", 6))
        return 0;
    if (check_dbuf(t->db, t->pcm, &buf, &size))
        return 0;
    return buf == t->buf && size == t->bufsize && pages_ok(buf, size) &&
           pages_ok(t->db, DB_HDR);
}

/* One poll under the kernel lock. 0 = ok (*added bytes copied), -1 = a
 * kernel read failed (rc and errno of the call in *rc, *err, what in *what). */
static int poll_once(uaudio_tap *t, uint8_t *dst, size_t room, size_t *added,
                     int *rc, int *err, const char **what)
{
    uint64_t t0, t1, avail;
    size_t n, off, first;

    *added = 0;
    if (kread_fast(t->db + DB_TOTAL, &t0, 8, rc, err)) {
        *what = "counter";
        return -1;
    }
    if (!t->primed) {
        /* The first poll comes some ms after open: start from now. */
        t->primed = 1;
        t->last = t0 & ~3ULL;
        t->last_move_ms = now_ms();
        return 0;
    }
    if (t0 <= t->last)
        return 0;
    t->last_move_ms = now_ms();
    avail = (t0 - t->last) & ~3ULL;
    if (avail > t->bufsize - 256) {
        t->overruns++;
        if (t->overruns <= 5 || t->overruns % 100 == 0)
            log_line("uaudio: overrun #%llu (%llu bytes)",
                     (unsigned long long)t->overruns,
                     (unsigned long long)avail);
        t->last = t0 & ~3ULL;
        return 0;
    }
    n = (size_t)avail;
    if (n > room)
        n = room;
    if (!n)
        return 0;
    off = (size_t)(t->last % t->bufsize);
    first = t->bufsize - off;
    if (first > n)
        first = n;
    if (kread_fast(t->buf + off, t->tmp, first, rc, err) ||
        (first < n && kread_fast(t->buf, t->tmp + first, n - first, rc, err))) {
        *what = "buffer";
        return -1;
    }
    if (kread_fast(t->db + DB_TOTAL, &t1, 8, rc, err)) {
        *what = "counter";
        return -1;
    }
    if (t1 - t->last > t->bufsize) {
        t->races++;
        if (t->races <= 5 || t->races % 100 == 0)
            log_line("uaudio: overwritten during read #%llu",
                     (unsigned long long)t->races);
        t->last = t1 & ~3ULL;
        return 0;
    }
    memcpy(dst, t->tmp, n);
    t->last += n;
    *added = n;
    return 0;
}

/* Reader thread: poll the kernel counter every ~1.5 ms and move new bytes
 * into the local ring, so a slow consumer cannot make the kernel overwrite
 * audio we have not copied yet. */
static void *reader_main(void *arg)
{
    uaudio_tap *t = arg;
    int streak = 0;

    while (!t->stop && !t->dead) {
        size_t added = 0;
        int rc = 0, err = 0, bad;
        const char *what = "";
        long now = now_ms();

        hb_klock();
        if (now - t->last_check_ms >= CHECK_MS) {
            t->last_check_ms = now;
            if (!still_valid(t) && !still_valid(t)) {
                hb_kunlock();
                log_line("uaudio: device or buffer changed, stopping");
                t->dead = 1;
                break;
            }
        }
        bad = poll_once(t, t->rbuf, t->bufsize, &added, &rc, &err, &what);
        hb_kunlock();
        if (bad) {
            t->fails++;
            if (++streak >= 3) {
                log_line("uaudio: %s read failed (rc=%d errno=%d), giving up after %llu failures",
                         what, rc, err, (unsigned long long)t->fails);
                t->dead = 1;
                break;
            }
            log_line("uaudio: %s read failed (rc=%d errno=%d), retry %d",
                     what, rc, err, streak);
            usleep(500);
            continue;
        }
        streak = 0;
        if (added) {
            size_t pos, first;

            pthread_mutex_lock(&g_ring_mu);
            pos = (size_t)(t->wr & (RING_SIZE - 1));
            first = RING_SIZE - pos;
            if (first > added)
                first = added;
            memcpy(t->ring + pos, t->rbuf, first);
            if (first < added)
                memcpy(t->ring, t->rbuf + first, added - first);
            t->wr += added;
            if (t->wr - t->rd > MAX_LAG) {
                t->rd = t->wr - MAX_LAG;
                t->lag_drops++;
            }
            pthread_mutex_unlock(&g_ring_mu);
        } else if (t->primed && now - t->last_move_ms > STALL_MS) {
            log_line("uaudio: stream stopped for %d ms", STALL_MS);
            t->dead = 1;
            break;
        }
        usleep(POLL_US);
    }
    return NULL;
}

int uaudio_tap_read_s16(uaudio_tap *t, int16_t *out, int max_frames,
                        float *peak_abs)
{
    size_t want, got = 0, minb;
    long start;
    int peak = 0, i;

    if (peak_abs)
        *peak_abs = 0.f;
    if (!t || !out || max_frames <= 0 || t->dead)
        return -1;
    want = (size_t)max_frames * 4;
    minb = (max_frames < MIN_FRAMES ? (size_t)max_frames : MIN_FRAMES) * 4;
    start = now_ms();
    for (;;) {
        size_t avail, pos, first;

        pthread_mutex_lock(&g_ring_mu);
        avail = (size_t)(t->wr - t->rd) & ~(size_t)3;
        if (avail >= minb || now_ms() - start >= WAIT_MS) {
            got = avail < want ? avail : want;
            pos = (size_t)(t->rd & (RING_SIZE - 1));
            first = RING_SIZE - pos;
            if (first > got)
                first = got;
            memcpy(out, t->ring + pos, first);
            if (first < got)
                memcpy((uint8_t *)out + first, t->ring, got - first);
            t->rd += got;
            pthread_mutex_unlock(&g_ring_mu);
            break;
        }
        pthread_mutex_unlock(&g_ring_mu);
        if (t->dead)
            return -1;
        usleep(1000);
    }
    for (i = 0; i < (int)(got / 2); i++) {
        int v = out[i];

        if (v < 0)
            v = -v;
        if (v > peak)
            peak = v;
    }
    t->reads++;
    if (peak_abs)
        *peak_abs = (float)peak / 32768.f;
    return (int)(got / 4);
}

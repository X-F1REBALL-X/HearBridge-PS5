/* Developed by X-F1REBALL-X. */
#include "ctl.h"
#include "rate.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static long mono_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec;
}

long ctl_uptime_s(const hb_ctl *c) { return mono_s() - c->t0_s; }
long ctl_mono_s(void) { return mono_s(); }

hb_ctl g_ctl;

static uint64_t mix64(uint64_t x)
{
    x ^= x >> 30; x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 27; x *= 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

void ctl_new_token(hb_ctl *c)
{
    static uint64_t counter;
    unsigned char b[HB_TOKEN_LEN / 2];
    size_t got = 0;
    int i;
    FILE *f = fopen("/dev/urandom", "rb");

    if (f) {
        got = fread(b, 1, sizeof b, f);
        fclose(f);
    }
    if (got != sizeof b) {
        /* No /dev/urandom: not cryptographic, but unguessable enough for a
         * LAN page (clock nanoseconds, pid, stack address, call count). */
        struct timespec rt, mt;
        uint64_t s;
        clock_gettime(CLOCK_REALTIME, &rt);
        clock_gettime(CLOCK_MONOTONIC, &mt);
        s = (uint64_t)rt.tv_sec * 1000000007ULL ^ (uint64_t)rt.tv_nsec ^
            ((uint64_t)mt.tv_nsec << 21) ^ ((uint64_t)getpid() << 40) ^
            (uint64_t)(uintptr_t)&s ^ ++counter;
        for (i = 0; i < (int)sizeof b; i++) {
            if (!(i % 8)) s = mix64(s + 0x9e3779b97f4a7c15ULL);
            b[i] = (unsigned char)(s >> (8 * (i % 8)));
        }
    }
    for (i = 0; i < (int)sizeof b; i++)
        snprintf(c->token + 2 * i, 3, "%02x", b[i]);
}

void ctl_init(hb_ctl *c, const char *version)
{
    memset(c, 0, sizeof *c);
    pthread_mutex_init(&c->mu, NULL);
    c->gain_pct = HB_GAIN_DEFAULT_PCT;
    c->req_hs_volume = -1;
    c->hs_volume = -1;
    c->key_vol = 1;
    c->auto_connect = 1;
    c->chip_vid = c->chip_pid = -1;
    c->bt_pref[0] = 0;
    c->bt_nodes_n = 0;
    c->bt_adapters_n = 0;
    c->req_adapter = 0;
    c->battery = -1;
    c->batt_pct = -1;
    c->batt_src = 0;
    c->batt_chg = -1;
    c->batt_none = 0;
    c->link_rssi = 127;
    c->link_lq = -1;
    c->link_score = -1;
    strcpy(c->state_dir, "/data/hearbridge");
    strcpy(c->mnt_root, "/mnt");
    c->latency_ms = HB_QUEUE_LOW_MS;
    c->latency_auto = 1;
    strncpy(c->version, version, sizeof c->version - 1);
    strcpy(c->state, "starting");
    c->t0_s = mono_s();
    ctl_new_token(c);
}

/* Headset volume 0..127 scales the base gain linearly (127 = full base
 * gain), so the headset's own volume buttons / app move our level too. */
int ctl_effective_gain_milli(int gain_pct, int muted, int hs_volume)
{
    long g;
    if (muted) return 0;
    if (gain_pct < 0) gain_pct = 0;
    if (gain_pct > HB_GAIN_MAX_PCT) gain_pct = HB_GAIN_MAX_PCT;
    {
        /* Up to 100 %: linear. Above, the boost follows pct^1.43 so the top
         * of the slider uses the headroom the quiet console capture leaves
         * (500 % = x10, +20 dB); the limiter keeps it clean. */
        static const int pts[5] = { 1000, 2694, 4818, 7262, 10000 };   /* 100..500 % */
        if (gain_pct <= 100) g = (long)gain_pct * 10;
        else {
            int k = (gain_pct - 100) / 100, f = (gain_pct - 100) % 100;
            if (k >= 4) g = pts[4];
            else g = pts[k] + (long)(pts[k + 1] - pts[k]) * f / 100;
        }
    }
    if (hs_volume >= 0) g = g * (hs_volume > 127 ? 127 : hs_volume) / 127;
    return (int)g;
}

void ctl_clear_link(hb_ctl *c, int drop_device)
{
    if (drop_device) c->device[0] = 0;
    c->hs_volume = -1;
    c->avrcp = 0;
    c->battery = -1;
    c->batt_pct = -1;
    c->batt_src = 0;
    c->batt_chg = -1;
    c->batt_none = 0;
    c->link_rssi = 127;
    c->link_lq = -1;
    c->link_score = -1;
    c->drops_min = 0;
    c->pkts = c->frames = c->empty_reads = c->dropped = 0;
    c->peak_milli = c->out_peak_milli = 0;
    c->codec[0] = 0;
    c->codec_avail = 0;
    c->xq_low = 0;
    c->sample_rate = c->bitpool = c->backlog = 0;
    c->audio_src = 0;
    c->per_packet = c->bitpool_lo = c->bitpool_hi = 0;
}

void ctl_event_locked(hb_ctl *c, const char *line)
{
    if (!c || !line || !line[0]) return;
    /* an exact repeat of the last line (noisy reconnect / status spam) is not
     * added again; its time moves on, so it shows when it last happened */
    if (c->event_n > 0 && !strcmp(c->events[c->event_n - 1], line)) {
        c->event_t[c->event_n - 1] = mono_s();
        return;
    }
    if (c->event_n >= HB_EVENT_N) {
        memmove(c->events[0], c->events[1], sizeof c->events[0] * (HB_EVENT_N - 1));
        memmove(c->event_t, c->event_t + 1, sizeof c->event_t[0] * (HB_EVENT_N - 1));
        c->event_n = HB_EVENT_N - 1;
    }
    snprintf(c->events[c->event_n], sizeof c->events[0], "%s", line);
    c->event_t[c->event_n] = mono_s();
    c->event_n++;
}

int ctl_event_ages_locked(const hb_ctl *c, long now_s, char *out, int cap)
{
    int i, n;
    if (!c || !out || cap < 3) return -1;
    n = snprintf(out, (size_t)cap, "[");
    for (i = 0; i < c->event_n && i < HB_EVENT_N; i++) {
        long age = now_s - c->event_t[i];
        if (age < 0) age = 0;
        n += snprintf(out + n, (size_t)(cap - n), "%s%ld", i ? "," : "", age);
        if (n >= cap - 1) return -1;
    }
    n += snprintf(out + n, (size_t)(cap - n), "]");
    return n < cap ? n : -1;
}

void ctl_event(hb_ctl *c, const char *line)
{
    if (!c || !line || !line[0]) return;
    CTL_LOCK(c);
    ctl_event_locked(c, line);
    CTL_UNLOCK(c);
}

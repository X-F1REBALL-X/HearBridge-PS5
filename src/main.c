/* HearBridge PS5 — Bluetooth A2DP audio for the console.
 *
 * Saved device (headset.ini addr+key) → reconnect; else Inquiry → audio
 * CoD candidates → SSP pair → SDP A2DP Sink (0x110B) → AVDTP (SNK+SBC) →
 * Avcap2 capture → SBC encode → paced media packets. Streams until the
 * stop file appears; reconnects when the link drops.
 *
 * Shares the controller with the system stack (never resets it).
 * Stop: create /data/hearbridge/stop (polled every ~500 ms).
 * Headphones/speaker: pairing mode for first use; powered on afterwards.
 * Developed by X-F1REBALL-X.
 */
#include "a2dp/a2dp.h"
#include "a2dp/avdtp.h"
#include "a2dp/btlink.h"
#include "a2dp/headset_ini.h"
#include "a2dp/paired.h"
#include "a2dp/devclass.h"
#include "a2dp/rate.h"
#include "a2dp/ldac.h"
#include "a2dp/aac_enc.h"
#include "a2dp/codecpol.h"
#include "a2dp/ldac_enc.h"
#include "a2dp/sbc.h"
#include "a2dp/sdp_a2dp.h"
#include "avcap2.h"
#include "diag.h"
#include "sysinfo.h"
#include "hci_cmd.h"
#include "hci_usb.h"
#include "adapter_pref.h"
#include "adapter.h"
#include "host_bdaddr.h"
#include "blocklist.h"
#include "hcidbg.h"
#include "btchip.h"
#include "realtek_fw.h"
#include "acl_track.h"
#include "lock.h"
#include "log.h"
#include "notify.h"
#include "tile.h"
#include "stop.h"
#include "util.h"
#include "version.h"
#include "ctl.h"
#include "gain.h"
#include "hsprefs.h"
#include "eq.h"
#include "cswitch.h"
#include "rejoin.h"
#include "forgot.h"
#include "connreq.h"
#include "autopick.h"
#include "http.h"
#include "linkq.h"
#include "alerts.h"
#include "avrcp.h"
#include "night.h"
#include "linktune.h"
#include "rest_sys.h"
#include "gameprof.h"
#include "game_sys.h"
#include "backup.h"
#include "takeover.h"
#include "utf8.h"

#include <pthread.h>
#include <time.h>

#include <sys/stat.h>

#include <errno.h>

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define STATE_DIR "/data/hearbridge"
#define LOG_PATH  STATE_DIR "/hearbridge.log"
#define LOCK_PATH STATE_DIR "/hearbridge.lock"
#define TONE_PATH STATE_DIR "/tone"          /* exists → 1 kHz test tone */
#define GAIN_PATH STATE_DIR "/gain"          /* text: linear gain, e.g. 5 */
#define KEYVOL_PATH STATE_DIR "/keyvol"      /* "0": earbud next / previous keys stay track keys */
#define AUTOCONN_PATH STATE_DIR "/autoconnect" /* "0": no startup auto-reconnect on USB adapter */
#define DUMP_PATH STATE_DIR "/media_dump.bin"
#define DUMP_FLAG_PATH STATE_DIR "/media_dump"   /* exists → dump the first media packets (debug) */
#define NO_TILE_PATH STATE_DIR "/no_tile"      /* exists → never add the home tile */
#define RM_TILE_PATH STATE_DIR "/remove_tile"  /* exists → remove the tile once */
#define TILE_URL_PATH STATE_DIR "/tile_url"    /* optional: deep link for the tile ("start" = fallback page) */
#define DIAG_PATH STATE_DIR "/diag.txt"        /* diagnostics report, also at /api/diag */
#define HCI_DEBUG_PATH STATE_DIR "/hci_debug"  /* exists → /api/hcilog trace + /api/hci raw commands */
#define CHIP_PATH STATE_DIR "/chip"            /* optional: "mediatek" or "marvell" forces the chip profile */
#define DUMP_PKTS 200

#define PCM_CAP_FRAMES  1024  /* matches Avcap2 READ_BYTES / (2*sizeof float) */

static const char g_version_tag[] __attribute__((used)) =
    "hearbridge-version " HEARBRIDGE_VERSION;
static const char g_author_tag[] __attribute__((used)) =
    "hearbridge-author X-F1REBALL-X";

static void log_choice(const char *what, const headset_ini *ini)
{
    char astr[18];
    hci_addr_str(ini->addr, astr); /* console log only — never committed */
    log_line("select: %s %s \"%s\" CoD %06x", what, astr,
             ini->name[0] ? ini->name : "-", (unsigned)ini->cod);
}

/* Encrypted ACL with the stored key, then strict SDP A2DP Sink check.
 * Returns 1 with link and psm set; 0 = connect failed; -1 = no sink. */
static int connect_abort(const unsigned char addr[6]);
/* 1 while the current attempt comes from the user (Connect / Reconnect /
 * a pick); background retries show "disconnected", not "connecting", and
 * use one short page per device. */
static int g_user_connect;
/* 1 during a background page nobody pressed for (rejoin after a drop, the
 * idle auto page): another saved headset calling in wins over it. */
static int g_bg_page;
/* Background pages of saved headsets (rejoin after a drop and idle auto
 * pages share it, #29). Reset only by a stream that came up, a Connect /
 * pick by the user, or a real console wake: a page reload, Scan or the
 * return to idle no longer starts a new round of pages. */
static int g_bg_pages;
static void note_event(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void set_why(const char *key);
static void ctl_set_state(const char *st, const char *dev);
static int probe_link(btlink *link, headset_ini *ini, btlink **linkp, unsigned *psm);
static void idle_pump(hci_t hci, int ms);
static int g_kept_link;
static unsigned char g_target[6];        /* device being paged / paired / used */
static int g_have_target;
static int set_target(const unsigned char *a);
static btlink *g_ready;          /* headset already connected in (gentle rejoin) */
static unsigned g_ready_psm;
static long g_av_fail_ms;   /* last AVDTP failure: the headset needs a moment */     /* the current link is the kept pairing ACL */

/* Idle: keep reading HCI events (link tracking sees a headset that
 * connects by itself) instead of sleeping; nothing is answered here. */
static void idle_pump(hci_t hci, int ms)
{
    unsigned char ev[HCI_PKT_MAX];
    hcidbg_service(hci);
    if (!hci.ops || hci.ops->pump(hci.ctx, ms) < 0) { usleep((useconds_t)ms * 1000); return; }
    while (hci.ops->next_event(hci.ctx, ev, (int)sizeof ev) > 0) { }
    while (hci.ops->next_acl(hci.ctx, ev, (int)sizeof ev) > 0) { }
}

/* The Bluetooth USB device is gone (rest mode resets it) and it was not a
 * Stop: everything has to be reopened. */
static int transport_dead(hci_t hci)
{
    if (!hci.ops || hb_stop_requested()) return 0;
    return hci.ops->pump(hci.ctx, 0) < 0 && !hb_stop_requested();
}

static long wall_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (long)ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

/* Console slept since the last call (rest mode)? Checked by every idle loop. */
static long g_tick_mono, g_tick_wall;
static int woke_up(void)
{
    long m = now_ms(), w = wall_ms();
    int gap = hb_resume_gap(g_tick_mono, m, g_tick_wall, w, HB_WAKE_GAP_MS);
    g_tick_mono = m;
    g_tick_wall = w;
    return gap;
}

static void bg_tick(headset_ini *ini);

/* Accept an inbound connection from this one saved device (only while the
 * user's Connect is running). 1 = encrypted link up on `link`. */
static int accept_one(btlink *link, const headset_ini *ini, int ms)
{
    unsigned char a[1][6], k[1][16], kt[1];
    int which = -1;
    memcpy(a[0], ini->addr, 6);
    memcpy(k[0], ini->link_key, 16);
    kt[0] = ini->key_type;
    return btlink_accept(link, (const unsigned char (*)[6])a,
                         (const unsigned char (*)[16])k, kt, 1, ms, &which) && which == 0;
}

/* How long a page may take. A headset that is there answers in a
 * second or two; this only bounds a miss. Long enough that a slow page
 * still finishes, short enough that we do not sit for half a minute. */
#define HB_PAGE_MS 5000
#define HB_BG_PAGE_MS 1500
#define AUTO_OFF_FILE STATE_DIR "/no_auto_connect"   /* kill switch: create the file to turn it off */
#define HB_LW_MS 25000          /* listen window: full reads, no paging, while a page is open */
#define HB_LW_REARM_MS 60000    /* a new window earliest this long after the last one ended */
#define HB_LW_SEEN_MS 8000      /* the page counts as open this long after its last status poll */
#define HB_DROPPED_LISTEN_MS 10000   /* page to a just-left headset failed: listen this long */
#define HB_VOLQ_MS     15000   /* page open, no volume report this long: ask the headset again */
#define HB_VOLQ_PAGE_MS 5000   /* page counts as open while it polled within this */
#define HB_BATT_WAIT_MS 8000   /* no battery report by then: "Not shown by this headset" */
/* After a hang-up right after encryption: wait this long for its own call. */
#define HB_CALLBACK_MS 2500
static int probe_after(hci_t hci, btlink *link, headset_ini *ini, btlink **linkp, unsigned *psm);
static void turn_down_other_calls(hci_t hci, const unsigned char target[6]);

static int connect_and_probe(hci_t hci, headset_ini *ini, btlink **linkp,
                             unsigned *psm, int timeout_ms)
{
    btlink *link = NULL;

    *linkp = NULL;
    if (connect_abort(ini->addr)) {
        log_line("select: connect aborted for a page command");
        return 0;
    }
    if (!g_user_connect && g_av_fail_ms && now_ms() - g_av_fail_ms < 2500) {
        long w = g_av_fail_ms + 2500;
        log_line("select: waiting %ld ms after the last AVDTP failure", w - now_ms());
        while (now_ms() < w) idle_pump(hci, 50);
    }
    link = btlink_create(hci, 1021, 7);
    if (!link) return 0;
    turn_down_other_calls(hci, ini->addr);   /* nothing else holds the radio */
    (void)btlink_drop_stale(link, ini->addr);
    (void)btlink_pump(link, 50);              /* take in queued events (tracking) */
    {
        /* The headset may have connected to the controller by itself (it
         * pages its last host when it leaves the case). A link we did not
         * open: close it, then page. A request still waiting: accept it. */
        unsigned h = acl_track_handle(ini->addr);
        long age = acl_track_request_age(ini->addr, now_ms());
        if (h) {
            log_line("select: an ACL to this device already exists (handle %#05x) — closing it", h);
            (void)btlink_drop_handle(link, h, 2500);
        } else if (age >= 0 && age < ACL_REQ_PENDING_MS) {
            /* Its own call is still waiting: take it (a page now fails 0x0b). */
            if (accept_one(link, ini, 2000)) return probe_after(hci, link, ini, linkp, psm);
        }
    }
    if (!btlink_connect(link, ini->addr, 0x01, 0, ini->link_key, ini->key_type,
                        ini->name, (int)sizeof ini->name, timeout_ms)) {
        int ok = 0;
        if (btlink_last_connect_fail() == BTLINK_FAIL_OWN_LINK) {
            /* Our page was answered but authentication did not finish; btlink
             * closed that ACL. Not 0x0b: nothing else holds the headset. */
            log_line("select: the headset answered but authentication did not finish");
        } else if (btlink_last_connect_fail() == 0x04 && !g_bg_page && !connect_abort(ini->addr)) {
            /* Page timeout: the device may connect in on power-up. Listen
             * for its own request during this Connect only. */
            log_line("select: page timeout — listening briefly for the device to connect in");
            ok = accept_one(link, ini, 2000);
        } else if (!connect_abort(ini->addr) &&
                   (btlink_last_connect_fail() == 0x0B || btlink_last_connect_fail() == 0)) {
            unsigned h = acl_track_handle(ini->addr);
            if (h) {
                /* 0x0b: a link exists after all — close that handle, page once more. */
                log_line("select: 0x0b — closing the existing link %#05x and paging again", h);
                (void)btlink_drop_handle(link, h, 2500);
                ok = btlink_connect(link, ini->addr, 0x01, 0, ini->link_key, ini->key_type,
                                    ini->name, (int)sizeof ini->name, timeout_ms);
            } else {
                /* No handle of ours. The page was cancelled in btlink.
                 * Do not guess a handle (that drops a pad) and do not sit. */
                long age = acl_track_request_age(ini->addr, now_ms());
                log_line("select: 0x0b, no headset ACL of ours - page cancelled");
                if (age >= 0 && age < ACL_REQ_PENDING_MS) {
                    log_line("select: it is calling us (%ld ms ago) - accepting that instead", age);
                    ok = accept_one(link, ini, 2000);
                } else if (hci_usb_is_external()) {
                    /* A USB adapter is ours alone: no console stack can hold
                     * the headset on it, so a handle seen here would be our
                     * own. Do not close it as "the console's". */
                    log_line("select: held elsewhere (USB adapter, no console stack on it)");
                } else {
                    /* Held elsewhere: most likely the console's own stack
                     * took it. Its Connection Complete may still be on its
                     * way to us: watch for the handle a moment, and if it
                     * shows up close that link (it is this headset's, not
                     * a pad's) and page once more. */
                    long w = now_ms() + 1500;
                    while (!(h = acl_track_any_handle(ini->addr)) && now_ms() < w && !connect_abort(ini->addr))
                        if (btlink_pump(link, 50) < 0) break;
                    if (h) {
                        log_line("select: the console holds it on handle %#05x - closing that link and paging again", h);
                        (void)btlink_drop_handle(link, h, 2500);
                        ok = btlink_connect(link, ini->addr, 0x01, 0, ini->link_key, ini->key_type,
                                            ini->name, (int)sizeof ini->name, timeout_ms);
                    } else {
                        log_line("select: held elsewhere and its link is not visible to us");
                    }
                }
            }
        }
        if (!ok) {
            btlink_destroy(link);
            return 0;
        }
    }
    if (!link) return 0;
    return probe_after(hci, link, ini, linkp, psm);
}

/* probe_link, and when a saved headset hangs up right after encryption,
 * give it a moment to call back before anyone pages it again. The Xbox
 * headset drops a link we opened (0x13, ~15 ms after its Device ID lookup)
 * and calls the console itself 0.2-1.1 s later (16 log); accepted, that
 * call streams (12 log). */
static int probe_after(hci_t hci, btlink *link, headset_ini *ini, btlink **linkp, unsigned *psm)
{
    int pr = probe_link(link, ini, linkp, psm);
    if (pr == -3 && ini->ok && !connect_abort(ini->addr)) {
        /* Stalled config on that ACL: a new link works right away (same as
         * pressing Reconnect), so page again now instead of retrying the
         * dead one for ~50 s. */
        btlink *re;
        long w = now_ms() + 200;
        log_line("select: fresh reconnect to %s", ini->name[0] ? ini->name : "the headset");
        while (now_ms() < w && !connect_abort(ini->addr)) idle_pump(hci, 50);
        re = btlink_create(hci, 1021, 7);
        if (!re) return -2;
        if (!btlink_connect(re, ini->addr, 0x01, 0, ini->link_key, ini->key_type,
                            ini->name, (int)sizeof ini->name, 10000)) {
            log_line("select: fresh reconnect failed");
            btlink_destroy(re);
            return -2;
        }
        pr = probe_link(re, ini, linkp, psm);
        return pr == -3 ? -2 : pr;
    }
    if (pr == -2 && ini->ok && !connect_abort(ini->addr)) {
        btlink *in;
        log_line("select: waiting %d ms for %s to call back", HB_CALLBACK_MS,
                 ini->name[0] ? ini->name : "the headset");
        if (g_user_connect)
            note_event("%s hung up, waiting for it to call back", ini->name[0] ? ini->name : "The headset");
        in = btlink_create(hci, 1021, 7);
        if (!in) return pr;
        if (!accept_one(in, ini, HB_CALLBACK_MS)) {
            log_line("select: no call back");
            btlink_destroy(in);
            return pr;
        }
        pr = probe_link(in, ini, linkp, psm);   /* once: no loop */
    }
    return pr;
}

/* SDP check on an encrypted link; on success the link is handed out. */
static int probe_link(btlink *link, headset_ini *ini, btlink **linkp, unsigned *psm)
{
    int sdp;
    {
        /* Short look for channels the headset opens itself; a link that
         * dropped meanwhile fails at once instead of SDP/AVDTP on a dead link. */
        /* A headset that called us usually opens SDP, then AVDTP itself:
         * give it 1.5 s before we open AVDTP on its link ourselves. */
        long w = now_ms() + (btlink_is_incoming(link) ? 1500 : 150);
        while (now_ms() < w) {
            if (btlink_pump(link, 30) < 0) break;
            if (!btlink_is_up(link) || btlink_chan_find_inbound(link, BTLINK_PSM_AVDTP)) break;
        }
        if (!btlink_is_up(link)) {
            log_line("select: headset dropped the link right after encryption (reason %#04x)",
                     btlink_last_disc_reason());
            btlink_destroy(link);
            return -2;
        }
    }
    note_event("Connected securely");
    if (ini->ok && (btlink_chan_find_inbound(link, BTLINK_PSM_AVDTP) ||
                    btlink_chan_find_inbound(link, BTLINK_PSM_SDP))) {
        /* A saved audio device that opened SDP/AVDTP to us itself: no need
         * for our own SDP on top of its channels (it can stall them). */
        log_line("select: headset opened its own channels — skipping our SDP");
        *psm = BTLINK_PSM_AVDTP;
        *linkp = link;
        return 1;
    }
    /* Config normally completes in ~50 ms; a stalled one (peer never sends
     * its CFG_REQ) is caught after 1.5 s and the link is redone fresh.
     * A peer that stayed silent since ACL up (healthy ones send their own
     * INFO_REQ within ~25 ms; stalled ones never did) gets 0.6 s. */
    btlink_set_cfg_timeout(link, btlink_peer_sig_seen(link) ? 1500 : 600);
    sdp = sdp_probe_a2dp_sink(link, 6000, psm);
    btlink_set_cfg_timeout(link, 0);
    if (btlink_peer_cfg_dead(link)) {
        log_line("select: headset never configures a channel on this link - dropping it for a fresh one");
        btlink_disconnect(link);
        btlink_destroy(link);
        return -3;
    }
    if (sdp == 0) {
        log_choice("no A2DP Sink in SDP — rejecting", ini);
        btlink_disconnect(link);
        btlink_destroy(link);
        return -1;
    }
    if (sdp < 0)
        log_line("select: SDP inconclusive — trying AVDTP on PSM %#x "
                 "(Discover must show an Audio SNK)", *psm);
    *linkp = link;
    return 1;
}

#define DEVICES_JSON  STATE_DIR "/devices.json"
#define SELECT_TXT    STATE_DIR "/select.txt"
#define STATUS_TXT    STATE_DIR "/status.txt"
#define PAIRED_INI    STATE_DIR "/paired.ini"
#define SAVED_JSON    STATE_DIR "/saved.json"
#define SELECT_WAIT_S 86400 /* manual mode: wait for a choice indefinitely */
/* A scan (button or page refresh) runs inquiries back to back for
 * SCAN_WINDOW_S. Each result is written to devices.json as it arrives.
 * The list stays until the next scan. */
#define SCAN_WINDOW_S 15   /* short: the radio is shared with the DualSense (12 -> 15: MediaTek, #35) */

static void write_status(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void write_status(const char *fmt, ...)
{
    char line[128];
    FILE *f;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    /* Mirror to the web page: state = first word, detail = whole line. */
    CTL_LOCK(&g_ctl);
    snprintf(g_ctl.detail, sizeof g_ctl.detail, "%s", line);
    {
        size_t i = 0;
        while (line[i] && line[i] != ' ' && i + 1 < sizeof g_ctl.state) {
            g_ctl.state[i] = line[i];
            i++;
        }
        g_ctl.state[i] = 0;
    }
    CTL_UNLOCK(&g_ctl);
    f = fopen(STATUS_TXT ".tmp", "w");
    if (!f) return;
    fputs(line, f);
    fputc('\n', f);
    fclose(f);
    rename(STATUS_TXT ".tmp", STATUS_TXT);
}

static void json_str(FILE *f, const char *s)
{
    fputc('"', f);
    for (; *s; s++) {
        unsigned char ch = (unsigned char)*s;
        if (ch == '"' || ch == '\\') fprintf(f, "\\%c", ch);
        else if (ch < 0x20) fprintf(f, "\\u%04x", ch);
        else fputc(ch, f);
    }
    fputc('"', f);
}

/* Runtime-only list of audio candidates for the chooser page. Written
 * atomically (tmp + rename). Addresses live only on the console. */
static int g_dev_quiet;               /* live updates during a scan: no log line */

static void write_devices(const a2dp_inq_dev *found, const int *order, int n)
{
    FILE *f = fopen(DEVICES_JSON ".tmp", "w");
    int i, w = 0;
    if (!f) {
        log_line("select: cannot write %s", DEVICES_JSON);
        return;
    }
    fprintf(f, "{\n  \"version\": 1,\n  \"scanned_ms\": %ld,\n  \"devices\": [", now_ms());
    for (i = 0; i < n; i++) {
        const a2dp_inq_dev *d = &found[order[i]];
        char astr[18];
        if (hb_block_auto(d->addr, d->cod, d->name)) {
            char ba[18];
            hci_addr_str(d->addr, ba);
            log_line("blocklist: %s CoD %06x \"%s\" is a game controller - auto-blocked", ba,
                     (unsigned)d->cod, d->name);
        }
        if (hb_block_has(d->addr)) continue;            /* #34: blocklist */
        if (hb_dev_rank(d->cod, d->name) < 0) continue;   /* never list TVs, phones, car kits */
        hci_addr_str(d->addr, astr);
        fprintf(f, "%s\n    {\"index\": %d, \"addr\": \"%s\", \"name\": ",
                w++ ? "," : "", i, astr);
        json_str(f, d->name);
        {
            const char *k = hb_dev_kind(d->cod, d->name);
            fprintf(f, ", \"cod\": \"%06x\", \"kind\": \"%s\", \"rssi\": ", (unsigned)d->cod,
                    k ? k : "audio");
        }
        if (d->have_rssi) fprintf(f, "%d}", d->rssi);
        else fprintf(f, "null}");
    }
    fprintf(f, "\n  ]\n}\n");
    fclose(f);
    rename(DEVICES_JSON ".tmp", DEVICES_JSON);
    if (!g_dev_quiet) log_line("select: wrote %d device(s) to %s", w, DEVICES_JSON);
}


/* ---- last-seen devices: merged within a scan, kept until the next one -- */
static a2dp_inq_dev g_seen[A2DP_INQ_MAX];
static long g_seen_ms[A2DP_INQ_MAX];
static int g_nseen;

static void seen_clear(void)
{
    g_nseen = 0;
    a2dp_rank_log_reset();
}

static void seen_merge(const a2dp_inq_dev *devs, int n)
{
    long now = now_ms();
    int i, j;
    /* No time expiry: what the last scan found stays listed until the
     * next Scan press (seen_clear). */
    for (i = 0; i < n; i++) {
        for (j = 0; j < g_nseen; j++)
            if (!memcmp(g_seen[j].addr, devs[i].addr, 6)) break;
        if (j == g_nseen) {
            if (g_nseen >= A2DP_INQ_MAX) continue;
            g_nseen++;
            g_seen[j] = devs[i];
        } else {
            char keep[A2DP_NAME_MAX];
            memcpy(keep, g_seen[j].name, sizeof keep);
            g_seen[j] = devs[i];
            if (!g_seen[j].name[0]) memcpy(g_seen[j].name, keep, sizeof keep);
        }
        g_seen_ms[j] = now;
    }
}

/* Merge results and rewrite devices.json from the last-seen list. */
static int seen_publish(const a2dp_inq_dev *devs, int n, a2dp_inq_dev *found,
                        int *order, int *nfound)
{
    int ncand;
    seen_merge(devs, n);
    memcpy(found, g_seen, sizeof g_seen);
    *nfound = g_nseen;
    ncand = a2dp_rank_sinks(found, *nfound, NULL, order, A2DP_INQ_MAX);
    write_devices(found, order, ncand);
    return ncand;
}

static void inquiry_progress(const a2dp_inq_dev *devs, int n)
{
    a2dp_inq_dev f[A2DP_INQ_MAX];
    int o[A2DP_INQ_MAX], nf;
    g_dev_quiet = 1;
    (void)seen_publish(devs, n, f, o, &nf);
    g_dev_quiet = 0;
}

/* ---- web commands (select.txt) and the saved-device list ------------- */
enum { CMD_NONE, CMD_ADDR, CMD_INDEX, CMD_SCAN, CMD_RECONNECT, CMD_FORGET_CUR, CMD_AUTO_RECONNECT };
typedef struct { int kind, index, user; unsigned char addr[6]; } hb_cmd;   /* user: Scan button */

static headset_ini g_paired[PAIRED_MAX];
static int g_npaired;
static hb_cmd g_pending;              /* command that ended the last session */
static hb_cswitch g_cs;               /* codec switch that needs a reconnect */

static void publish_saved(const headset_ini *cur)
{
    char js[4096];
    int n = paired_json(g_paired, g_npaired, cur && cur->ok ? cur->addr : NULL, js, sizeof js);
    FILE *f;
    if (n < 0 || !(f = fopen(SAVED_JSON ".tmp", "w"))) return;
    fwrite(js, 1, (size_t)n, f);
    fclose(f);
    rename(SAVED_JSON ".tmp", SAVED_JSON);
}

/* The device the user picked last wins: for WANT_HOLD_S after a pick,
 * auto-reconnect only tries that one, so it cannot steal the link back
 * to the previous headset. */
#define WANT_HOLD_S 120
static unsigned char g_want[6];
static long g_want_until;

static void want_device(const unsigned char addr[6])
{
    memcpy(g_want, addr, 6);
    g_want_until = now_ms() + WANT_HOLD_S * 1000L;
}

static int want_blocks(const unsigned char addr[6])
{
    return g_want_until && now_ms() < g_want_until && memcmp(g_want, addr, 6) != 0;
}

/* Saved devices the user disconnected by hand: auto-reconnect leaves them
 * alone until Connect is pressed for them (or HearBridge restarts). */
static unsigned char g_hold[PAIRED_MAX][6];
static unsigned char g_hold_man[PAIRED_MAX];   /* 1: Disconnect pressed for it */
static int g_nhold;

static long g_hold_ms;     /* when the last hold was set */
/* After a case / power-off: ignore bounce reconnects from the same headset
 * for a few seconds, then listen again so taking it out of the case connects. */
static unsigned char g_case_addr[6];
static long g_case_until;
static int g_case_on;

static int case_settling(const unsigned char a[6])
{
    return g_case_on && now_ms() < g_case_until && a && !memcmp(a, g_case_addr, 6);
}

static void case_settle_begin(const unsigned char a[6])
{
    if (!a) return;
    memcpy(g_case_addr, a, 6);
    g_case_until = now_ms() + 2500;
    g_case_on = 1;
    log_line("case: settle 2.5 s (no auto-accept bounce)");
}

static void case_settle_clear(void)
{
    g_case_on = 0;
    g_case_until = 0;
}

static int hold_idx(const unsigned char a[6])
{
    int i;
    for (i = 0; i < g_nhold; i++) if (!memcmp(g_hold[i], a, 6)) return i;
    return -1;
}
static int held(const unsigned char a[6])
{
    return hold_idx(a) >= 0;
}

/* Kept out of auto-accept and background pages right now. A manual
 * Disconnect holds it until the user picks it again (Connect, Reconnect,
 * a press on its row); a switch to another headset only for 30 s. */
static int held_now(const unsigned char a[6], long now)
{
    int i = hold_idx(a);
    return i >= 0 && (g_hold_man[i] || now - g_hold_ms < 30000);
}

static void hold_add(const unsigned char a[6], int manual)
{
    int i = hold_idx(a);
    g_hold_ms = now_ms();
    if (i >= 0) { if (manual) g_hold_man[i] = 1; return; }
    if (g_nhold >= PAIRED_MAX) return;
    g_hold_man[g_nhold] = (unsigned char)(manual != 0);
    memcpy(g_hold[g_nhold++], a, 6);
    log_line("saved: auto-reconnect paused for the disconnected device%s",
             manual ? " (until it is picked again)" : "");
}

/* The saved headset we disconnected last (switch / Disconnect) and when.
 * Its callback right after is accepted and closed cleanly, never turned
 * down busy (the Xbox Wireless Headset stops answering pages after that
 * until power cycled). */
static hb_dropped g_dropped;
static struct { unsigned char addr[6]; long t; int on; } g_accdrop;

/* Accept a just-left headset's call and close it with 0x13 once its ACL is
 * up (see the conn-req tick). */
static void accept_drop(hci_t hci, const unsigned char a[6])
{
    btlink_accept_request(hci, a, 1);
    memcpy(g_accdrop.addr, a, 6);
    g_accdrop.t = now_ms();
    g_accdrop.on = 1;
}

static void hold_clear(const unsigned char a[6])
{
    int i;
    for (i = 0; i < g_nhold; i++)
        if (!memcmp(g_hold[i], a, 6)) {
            memmove(g_hold[i], g_hold[i + 1], (size_t)(g_nhold - i - 1) * 6);
            memmove(g_hold_man + i, g_hold_man + i + 1, (size_t)(g_nhold - i - 1));
            g_nhold--;
            return;
        }
}


/* Never lose a good name/CoD: fill blanks from the saved entry or the scan. */
static void keep_identity(headset_ini *d)
{
    int i, s = paired_find(g_paired, g_npaired, d->addr);
    int blank = !d->name[0] || !strcmp(d->name, "-");
    if (s >= 0) {
        if (blank && g_paired[s].name[0] && strcmp(g_paired[s].name, "-")) {
            snprintf(d->name, sizeof d->name, "%s", g_paired[s].name); blank = 0;
        }
        if (!d->cod) d->cod = g_paired[s].cod;
    }
    for (i = 0; i < g_nseen; i++)
        if (!memcmp(g_seen[i].addr, d->addr, 6)) {
            if (blank && g_seen[i].name[0]) { snprintf(d->name, sizeof d->name, "%s", g_seen[i].name); blank = 0; }
            if (!d->cod) d->cod = g_seen[i].cod;
        }
}

static void remember_device(const headset_ini *din)
{
    headset_ini dd = *din, *d = &dd;
    if (!d->ok) return;
    hb_forgot_clear(d->addr);
    keep_identity(d);
    paired_put(g_paired, &g_npaired, PAIRED_MAX, d);
    if (!paired_save(PAIRED_INI, g_paired, g_npaired))
        log_line("saved: cannot write %s", PAIRED_INI);
    publish_saved(d);
}

/* Makes saved entry i the current headset (headset.ini). */
static int use_saved(int i, headset_ini *ini)
{
    if (i < 0 || i >= g_npaired) return 0;
    *ini = g_paired[i];
    ini->ok = ini->have_addr = 1;
    keep_identity(ini);
            if (!headset_ini_save(ini)) log_line("saved: cannot write headset.ini");
    publish_saved(ini);
    return 1;
}

/* A page command is waiting: long scans stop early for it. */
static unsigned g_cmd_seen;           /* last g_ctl.cmd_seq taken by poll_cmd */

static int cmd_waiting(void)
{
    unsigned seq;
    CTL_LOCK(&g_ctl);
    seq = g_ctl.cmd_seq;
    CTL_UNLOCK(&g_ctl);
    return seq != g_cmd_seen;
}

/* Another saved headset (not addr, not one just disconnected by hand) has
 * a call waiting at the controller: the user took it out of its case. */
static int other_saved_calling(const unsigned char addr[6])
{
    int i;
    long now = now_ms();
    for (i = 0; i < g_npaired; i++) {
        const unsigned char *a = g_paired[i].addr;
        long age;
        if (!memcmp(a, addr, 6)) continue;
        if (held_now(a, now)) continue;
        age = acl_track_request_age(a, now);
        if (age >= 0 && age < ACL_REQ_PENDING_MS && !acl_track_handle(a)) {
            static long logged;
            if (now - logged > 2000) {
                logged = now;
                log_line("select: another saved headset is calling in — stopping the background page for it");
            }
            return 1;
        }
    }
    return 0;
}

/* Stop the page / listen in progress for addr: a background attempt yields
 * to any page command; a user attempt yields to a Forget of it, a pick of
 * another device, Scan or Reconnect. */
static int g_rejoining;                    /* gentle_rejoin runs for g_rejoin_addr */
static unsigned char g_rejoin_addr[6];
static long g_lw_until;                    /* listen window open until (0 = none) */
static long g_lw_last_end;                 /* when the last window ended */
static int  g_lw_used;                     /* a window already ran in this idle period */
static int connect_abort(const unsigned char addr[6])
{
    FILE *f;
    char line[64];
    unsigned char a[6];
    int stop = 1, reset = 0, disc = 0;
    if (hb_stop_requested()) return 1;   /* Stop / exit: cancel the page now */
    CTL_LOCK(&g_ctl);
    reset = g_ctl.req_reset;
    disc = g_ctl.req_disconnect;
    if (g_ctl.req_adapter) { CTL_UNLOCK(&g_ctl); return 1; }  /* Settings: leave this radio */
    CTL_UNLOCK(&g_ctl);
    if (reset) return 1;                 /* drop our page, not anyone else's */
    if (disc) return 1;                  /* Disconnect pressed while it was connecting */
    if (!g_user_connect && (g_bg_page || (g_rejoining && !memcmp(addr, g_rejoin_addr, 6)))) {
        /* Disconnect pressed: no background page or rejoin of it goes on */
        int off;
        CTL_LOCK(&g_ctl);
        off = g_ctl.paused || g_ctl.req_disconnect;
        CTL_UNLOCK(&g_ctl);
        if (off) return 1;
    }
    if (g_bg_page && other_saved_calling(addr)) return 1;   /* taken out of its case: it wins */
    if (!cmd_waiting()) return 0;
    if (!g_user_connect) return 1;
    f = fopen(SELECT_TXT, "r");
    if (!f) return 0;
    if (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!strncmp(line, "forget ", 7))
            stop = headset_parse_addr(line + 7, a) && !memcmp(a, addr, 6);
        else if (!strcmp(line, "reconnect"))
            stop = 1;
        else if (!strcmp(line, "scan"))
            stop = 0;                    /* a refresh scan must not cancel this page */
        else if (!strcmp(line, "scanu"))
            stop = 1;                    /* the Scan button: the user wants the list */
        else if (headset_parse_addr(line, a))
            stop = 1;                    /* a new press starts again, same headset too */
    }
    fclose(f);
    return stop;
}

static int btlink_forget_abort(const unsigned char addr[6])
{
    return connect_abort(addr);
}

/* The waiting page command is a Connect / Reconnect that this headset
 * answers (its own address, or Reconnect while it is a saved one). */
static int press_is_for(const unsigned char addr[6])
{
    FILE *f;
    char line[64];
    unsigned char a[6];
    int yes = 0;
    if (!cmd_waiting()) return 0;
    f = fopen(SELECT_TXT, "r");
    if (!f) return 0;
    if (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!strcmp(line, "reconnect")) yes = paired_find(g_paired, g_npaired, addr) >= 0;
        else if (strncmp(line, "forget ", 7) && headset_parse_addr(line, a)) yes = !memcmp(a, addr, 6);
    }
    fclose(f);
    return yes;
}

/* A saved device answered a page or connected in: show "connecting" now. */
static void on_acl_up(const unsigned char addr[6])
{
    int i = paired_find(g_paired, g_npaired, addr);
    const char *nm = i >= 0 && g_paired[i].name[0] ? g_paired[i].name : "-";
    note_event("Connecting to %s", i >= 0 && g_paired[i].name[0] ? nm : "the headset");
    write_status("connecting %s", nm);
    ctl_set_state("connecting", i >= 0 ? g_paired[i].name : NULL);
}

static int g_stream_up;            /* run_session is streaming to ini */
/* Adapter switch from a live stream: set when the stream leaves for it,
 * with whether the old link's Disconnection Complete was seen. */
static int g_ad_switch_live, g_ad_close_ok;
/* Rest mode: the watcher asks the stream to stop (g_rest_stop), the stream
 * leaves g_rest_resume set, the watcher or the idle loop's own clock check
 * sees the wake (g_rest_wake) and the idle loop connects again. */
static volatile int g_rest_stop, g_rest_resume, g_rest_wake, g_rest_down;
static void prefs_forget(const unsigned char addr[6]);

/* Deletes everything saved for addr: key (paired.ini, headset.ini when it
 * is the current one), its settings file, its saved.json row. It is then
 * not accepted or paged again until it is paired again. */
static void forget_device(const unsigned char addr[6], headset_ini *ini, int cur)
{
    if (paired_drop(g_paired, &g_npaired, addr)) paired_save(PAIRED_INI, g_paired, g_npaired);
    hold_clear(addr);
    if (!memcmp(g_want, addr, 6)) g_want_until = 0;
    prefs_forget(addr);
    hb_forgot_add(addr);
    acl_track_request_clear(addr);
    if (cur || (ini->ok && !memcmp(ini->addr, addr, 6))) {
        unlink(HEADSET_INI_PATH);
        memset(ini, 0, sizeof *ini);
    }
    publish_saved(ini);
}

/* Reads and deletes select.txt. "forget" is handled here; forgetting the
 * current headset turns into a scan (while streaming: CMD_FORGET_CUR, the
 * stream disconnects cleanly first and deletes after). */
static int poll_cmd(hb_cmd *c, headset_ini *ini)
{
    FILE *f;
    char line[64];
    CTL_LOCK(&g_ctl);
    g_cmd_seen = g_ctl.cmd_seq;           /* consumed, whether or not the file reads */
    CTL_UNLOCK(&g_ctl);
    f = fopen(SELECT_TXT, "r");
    memset(c, 0, sizeof *c);
    if (!f) return 0;
    if (!fgets(line, sizeof line, f)) line[0] = 0;
    fclose(f);
    unlink(SELECT_TXT);
    line[strcspn(line, "\r\n")] = 0;
    if (!strcmp(line, "scan")) c->kind = CMD_SCAN;
    else if (!strcmp(line, "scanu")) { c->kind = CMD_SCAN; c->user = 1; }
    else if (!strcmp(line, "reconnect")) c->kind = CMD_RECONNECT;
    else if (!strncmp(line, "forget ", 7) && headset_parse_addr(line + 7, c->addr)) {
        int cur = ini->ok && !memcmp(ini->addr, c->addr, 6);
        int fi = paired_find(g_paired, g_npaired, c->addr), shown = 0;
        if (fi >= 0 && g_paired[fi].name[0]) {
            CTL_LOCK(&g_ctl);
            shown = !strcmp(g_ctl.device, g_paired[fi].name);
            CTL_UNLOCK(&g_ctl);
        }
        /* shown: it is the one being connected right now (maybe not headset.ini) */
        if (hb_forget_action(cur, g_stream_up) == HB_FORGET_AFTER_DISCONNECT) {
            log_line("saved: Forget of the connected headset — disconnecting it first");
            c->kind = CMD_FORGET_CUR;
            log_line("select: page command received: \"%s\"", line);
            return 1;
        }
        log_line("saved: forgot a device%s", cur || shown ? " (the current one)" : "");
        forget_device(c->addr, ini, cur);
        if (cur || shown) {
            c->kind = CMD_SCAN;            /* disconnect it and show the chooser */
            ctl_set_state("scanning", NULL);
            CTL_LOCK(&g_ctl);
            g_ctl.device[0] = 0;
            CTL_UNLOCK(&g_ctl);
            write_status("scanning");
        }
        publish_saved(ini);
    } else if (headset_parse_addr(line, c->addr)) c->kind = CMD_ADDR;
    else if (line[0] >= '0' && line[0] <= '9') { c->kind = CMD_INDEX; c->index = atoi(line); }
    else if (line[0]) log_line("select: ignoring \"%s\"", line);
    if (c->kind != CMD_NONE) log_line("select: page command received: \"%s\"", line);
    return c->kind != CMD_NONE;
}

static int connect_and_probe(hci_t hci, headset_ini *ini, btlink **linkp,
                             unsigned *psm, int timeout_ms);

/* Status label for a connect_and_probe failure. */
static const char *conn_fail_label(int r)
{
    if (r == -1) return "not-a2dp-sink";
    if (btlink_last_connect_fail() == 0x04) return "page-timeout";
    if (btlink_last_connect_fail() == 0x0B) return "link-held-elsewhere";
    if (btlink_last_connect_fail() == BTLINK_FAIL_OWN_LINK) return "auth-timeout";
    return "connect-failed";
}
static void set_why(const char *key);
static void ctl_set_state(const char *st, const char *dev);

/* Pair the chosen device (saves headset.ini), reconnect, SDP-check. */
static int try_device_(a2dp_session *asess, hci_t hci, const a2dp_inq_dev *d,
                       headset_ini *ini, btlink **linkp, unsigned *psm);
static int try_device(a2dp_session *asess, hci_t hci, const a2dp_inq_dev *d,
                      headset_ini *ini, btlink **linkp, unsigned *psm)
{
    unsigned char prev[6];
    int had, r;
    memcpy(prev, g_target, 6);
    had = set_target(d->addr);
    r = try_device_(asess, hci, d, ini, linkp, psm);
    set_target(had ? prev : NULL);
    return r;
}

static int try_device_(a2dp_session *asess, hci_t hci, const a2dp_inq_dev *d,
                       headset_ini *ini, btlink **linkp, unsigned *psm)
{
    a2dp_pair_result pr;

    log_line("select: trying CoD %06x \"%s\"", (unsigned)d->cod,
             d->name[0] ? d->name : "-");
    write_status("pairing %s", d->name[0] ? d->name : "-");
    notify("HearBridge: pairing\n%s", d->name[0] ? d->name : "audio device");
    memset(&pr, 0, sizeof pr);
    *linkp = NULL;
    a2dp_pair_keep_acl = 1;
    {
        int okp = a2dp_pair(asess, d, &pr);
        a2dp_pair_keep_acl = 0;
        if (!okp || !headset_ini_load(ini)) {
            if (okp && pr.handle >= 0) {          /* no ini: release the kept link */
                btlink *t = btlink_create(hci, 1021, 7);
                if (t) { (void)btlink_drop_handle(t, (unsigned)pr.handle, 1500); btlink_destroy(t); }
            }
            if (pr.need_pair_mode)
                note_event("%s didn't pair. Put it in pairing mode (hold the pair button until it flashes fast) and try again.",
                           d->name[0] ? d->name : "The headset");
            write_status("error pair-failed");
            return 0;
        }
    }
    if (d->name[0] && (!ini->name[0] || !strcmp(ini->name, "-")))
        snprintf(ini->name, sizeof ini->name, "%s", d->name);
    if (!ini->cod) ini->cod = d->cod;
    keep_identity(ini);
    if (!headset_ini_save(ini)) log_line("saved: cannot write headset.ini");
    remember_device(ini);              /* paired: keep the key even if the next step fails */
    if (pr.handle >= 0) {
        /* Stay on the pairing link (some headsets stop answering pages once
         * it drops). Fresh L2CAP state, ~300 ms settle, then SDP. */
        btlink *k = btlink_create(hci, 1021, 7);
        int sdp = 0;
        if (k && btlink_adopt(k, (unsigned)pr.handle, ini->addr, ini->link_key,
                              ini->key_type, ini->name)) {
            long w = now_ms() + 300;
            while (now_ms() < w) if (btlink_pump(k, 30) < 0) break;
            if (btlink_chan_find_inbound(k, BTLINK_PSM_AVDTP)) {
                log_line("select: headset opened AVDTP on the pairing link — skipping SDP");
                *psm = BTLINK_PSM_AVDTP;
                sdp = 1;
            } else if (btlink_is_up(k)) {
                /* One quick SDP try; a stuck channel means re-page instead. */
                btlink_set_cfg_timeout(k, 3500);
                sdp_one_round = 1;
                sdp = sdp_probe_a2dp_sink(k, 4000, psm);
                sdp_one_round = 0;
                btlink_set_cfg_timeout(k, 0);
            } else {
                sdp = -2;
            }
            if (sdp == 0) {
                log_choice("no A2DP Sink in SDP — rejecting", ini);
                btlink_disconnect(k);
                btlink_destroy(k);
                write_status("error not-a2dp-sink");
                return 0;
            }
            if (sdp > 0) {
                *linkp = k;
                g_kept_link = 1;
                log_choice("chosen", ini);
                write_status("connected %s", ini->name[0] ? ini->name : "-");
                return 1;
            }
        }
        if (k && !btlink_is_up(k) && !connect_abort(ini->addr)) {
            /* The headset itself dropped the new link: it usually comes
             * back on its own. Listen for it (stored key) before paging. */
            log_line("select: headset closed the pairing link, listening up to %d s for its call before paging",
                     HB_PAIR_CALLBACK_MS / 1000);
            btlink_destroy(k);
            k = btlink_create(hci, 1021, 7);          /* fresh state for the new link */
            if (k && accept_one(k, ini, HB_PAIR_CALLBACK_MS)) {
                int pr2 = probe_link(k, ini, linkp, psm);
                if (pr2 == 1) {
                    log_choice("chosen", ini);
                    write_status("connected %s", ini->name[0] ? ini->name : "-");
                    return 1;
                }
                if (pr2 == -1) { write_status("error not-a2dp-sink"); return 0; }
                if (pr2 < 0) return 0;                                /* k freed */  /* k freed */
            }
        }
        /* SDP did not work on the kept link: close it, page as before. */
        log_line("select: SDP on the pairing link failed (%d) — closing it and paging", sdp);
        if (k) {
            if (btlink_is_up(k)) btlink_disconnect(k);
            /* down already (headset closed it): nothing to close — handles
             * are reused controller-wide, never close one blindly */
            btlink_destroy(k);
        }
        {
            long w = now_ms() + 1000;
            while (now_ms() < w) idle_pump(hci, 50);
        }
    }
    {
        int r = connect_and_probe(hci, ini, linkp, psm, 45000);
        if (r != 1) {
            write_status("error %s", conn_fail_label(r));
            return 0;
        }
    }
    log_choice("chosen", ini);
    remember_device(ini);
    write_status("connected %s", ini->name[0] ? ini->name : "-");
    return 1;
}


/* Page scan: the headset connects in on its own (power on, out of the case).
 * 1 = encrypted link probed and handed out. */
static int listen_saved(hci_t hci, headset_ini *ini, btlink **linkp, unsigned *psm, int ms)
{
    btlink *link;
    int pr;
    if (!ini || !ini->ok || ms <= 0) return 0;
    link = btlink_create(hci, 1021, 7);
    if (!link) return 0;
    if (!accept_one(link, ini, ms)) {
        btlink_destroy(link);
        return 0;
    }
    if (press_is_for(ini->addr)) {
        /* The Connect press was for this headset, which joined by itself: done. */
        hb_cmd c;
        (void)poll_cmd(&c, ini);
        log_line("select: that press is answered by the incoming link");
    }
    pr = probe_link(link, ini, linkp, psm);
    return pr == 1;
}

/* Idle: accept any saved headset that connects in (power on, out of its
 * case). Never one the user disconnected by hand until it is picked again;
 * one left by a switch only after 30 s. 1 = link probed and handed out, *ini is
 * then that headset (saved as the current one). */
static int listen_any_saved(hci_t hci, headset_ini *ini, btlink **linkp, unsigned *psm, int ms)
{
    unsigned char a[8][6], k[8][16], kt[8];
    int idx[8], n = 0, i, which = -1, pr;
    btlink *link;
    headset_ini cand;
    for (i = 0; i < g_npaired && n < 8; i++) {
        if (held_now(g_paired[i].addr, now_ms())) continue;
        if (case_settling(g_paired[i].addr)) continue;
        memcpy(a[n], g_paired[i].addr, 6);
        memcpy(k[n], g_paired[i].link_key, 16);
        kt[n] = g_paired[i].key_type;
        idx[n++] = i;
    }
    if (!n) {                               /* nobody to listen for: wait, but in */
        long end = now_ms() + ms;           /* short slices so a press is seen */
        while (now_ms() < end && !hb_stop_requested() && !cmd_waiting())
            idle_pump(hci, 50);
        return 0;
    }
    link = btlink_create(hci, 1021, 7);
    if (!link) return 0;
    if (!btlink_accept(link, (const unsigned char (*)[6])a, (const unsigned char (*)[16])k, kt, n,
                       ms, &which) || which < 0 || which >= n) {
        btlink_destroy(link);
        return 0;
    }
    cand = g_paired[idx[which]];
    cand.ok = cand.have_addr = 1;
    if (press_is_for(cand.addr)) {          /* a press for it is answered by this link */
        hb_cmd c;
        (void)poll_cmd(&c, &cand);
    }
    if (held(cand.addr)) {                  /* a switch hold that ran out: auto-connect is back */
        hold_clear(cand.addr);
        CTL_LOCK(&g_ctl);
        g_ctl.paused = 0;
        CTL_UNLOCK(&g_ctl);
    }
    case_settle_clear();
    note_event("%s turned on, connecting", cand.name[0] ? cand.name : "Headset");
    pr = probe_link(link, &cand, linkp, psm);
    if (pr != 1) return 0;
    *ini = cand;
    keep_identity(ini);
    if (!headset_ini_save(ini)) log_line("saved: cannot write headset.ini");
    remember_device(ini);
    publish_saved(ini);
    return 1;
}

static int saved_peer(const unsigned char addr[6])
{
    return paired_find(g_paired, g_npaired, addr) >= 0 || hb_forgot_has(addr);
}

/* Connecting to target: a call still waiting from another of our saved (or
 * forgotten) headsets, e.g. the one just disconnected calling back, is
 * turned down first so the controller is not busy with it. */
static void turn_down_other_calls(hci_t hci, const unsigned char target[6])
{
    int i;
    long now = now_ms();
    for (i = 0; i < g_npaired + hb_forgot_count(); i++) {
        const unsigned char *a = i < g_npaired ? g_paired[i].addr : hb_forgot_at(i - g_npaired);
        long age;
        if (!a || !memcmp(a, target, 6)) continue;
        age = acl_track_request_age(a, now);
        if (age >= 0 && age < ACL_REQ_PENDING_MS && !acl_track_handle(a)) {
            if (i < g_npaired && hb_dropped_recent(&g_dropped, a, now, HB_DROPPED_MS)) accept_drop(hci, a);
            else btlink_reject_request(hci, a, 0x0D);
        }
    }
}

/* --- every incoming connection request gets an answer ----------------- */
static unsigned char g_stream_addr[6];   /* valid while g_stream_up */
static volatile int g_switch_req;        /* a saved headset called while we stream */
static unsigned char g_switch_addr[6];

static int set_target(const unsigned char *a)
{
    int had = g_have_target;
    if (a) { memcpy(g_target, a, 6); g_have_target = 1; }
    else g_have_target = 0;
    return had;
}

#define HB_YIELD_MS 8000

static void conn_req_hook(hci_t hci, const unsigned char *ev, int n)
{
    long now = now_ms();
    if (ev && n >= 12) {
        const unsigned char *a = ev + 2;
        if (case_settling(a)) {
            /* Case bounce right after lid close: turn down without hanging up
             * as 0x13 (that can stop some headsets answering when taken out). */
            btlink_reject_request(hci, a, 0x0D);
            log_line("case: rejected bounce call during settle");
            return;
        }
        unsigned cod = (unsigned)ev[8] | ((unsigned)ev[9] << 8) | ((unsigned)ev[10] << 16);
        int si = paired_find(g_paired, g_npaired, a), d;
        hb_cr_in in;
        char astr[18];
        if (ev[11] != 0x01) return;                  /* SCO/eSCO: not ours */
        memset(&in, 0, sizeof in);
        if (hb_block_auto(a, cod, NULL)) {
            hci_addr_str(a, astr);
            log_line("blocklist: %s CoD %06x is a game controller - auto-blocked", astr, cod);
        }
        in.blocked = hb_block_has(a);
        /* Audio class, or a saved headset (earbuds with an odd CoD were
         * allowed by name when paired) that is not a controller. */
        in.is_av = hb_cod_is_av(cod) ||
                   (si >= 0 && !hb_block_is_controller(cod, g_paired[si].name));
        in.saved = si >= 0;
        in.forgotten = hb_forgot_has(a);
        in.is_target = g_have_target && !memcmp(a, g_target, 6);
        in.streaming_other = g_stream_up && memcmp(a, g_stream_addr, 6) != 0;
        in.busy_other = (g_have_target && !in.is_target) ||
                        (g_stream_up && !memcmp(a, g_stream_addr, 6));
        in.held = held(a) && (g_stream_up || held_now(a, now));
        in.bg_page = g_bg_page && g_have_target && !in.is_target && !g_stream_up;
        in.just_dropped = in.saved && hb_dropped_recent(&g_dropped, a, now, HB_DROPPED_MS);
        d = hb_connreq_decide(&in);
        hci_addr_str(a, astr);
        log_line("conn-req: %s CoD %06x%s%s%s -> %s", astr, cod,
                 in.blocked ? " blocked" : "",
                 in.saved ? " saved" : in.forgotten ? " forgotten" : "",
                 in.is_target ? " (target)" : "", hb_connreq_name(d));
        switch (d) {
        case HB_CR_REJECT_UNKNOWN: btlink_reject_request(hci, a, 0x0F); break;
        case HB_CR_REJECT_BUSY:    btlink_reject_request(hci, a, 0x0D); break;
        case HB_CR_ACCEPT_DROP:    accept_drop(hci, a); break;
        case HB_CR_SWITCH:
            memcpy(g_switch_addr, a, 6);
            g_switch_req = 1;
            break;
        case HB_CR_LEAVE:
            /* #34: not ours (a pad): we already took its request off the
             * pipe, so get out of the way for its retry and its pairing. */
            hci_usb_yield(HB_YIELD_MS);
            break;
        default: break;                               /* TAKE: accepted by the state machine */
        }
        return;
    }
    {
        /* #34: tell the transport what our link needs (fewer reads armed =
         * more of the pad's traffic reaches the system). Sticky: a saved
         * headset that dropped is rejoining, so its call-back is caught. */
        hci_usb_hint(g_stream_up, g_have_target, g_rejoining || g_lw_until > 0);
        /* Safety net: a call from one of ours that nobody took within 5 s
         * is turned down (busy) before it blocks pages for ~25 s. */
        static long last;
        int i;
        if (g_accdrop.on) {
            /* A just-left headset we accepted: close it cleanly once up,
             * unless the user picked it again meanwhile. */
            unsigned h = acl_track_handle(g_accdrop.addr);
            if (g_have_target && !memcmp(g_target, g_accdrop.addr, 6)) {
                g_accdrop.on = 0;
                log_line("conn-req: the headset that called back was picked again, keeping it");
            } else if (h) {
                btlink_hci_disconnect(hci, h, 0x13);
                g_accdrop.on = 0;
            } else if (now - g_accdrop.t > 5000) {
                g_accdrop.on = 0;
                log_line("conn-req: the accepted call never came up");
            }
        }
        if (now - last < 500) return;
        last = now;
        for (i = 0; i < g_npaired + hb_forgot_count(); i++) {
            const unsigned char *a = i < g_npaired ? g_paired[i].addr : hb_forgot_at(i - g_npaired);
            long age;
            if (!a) continue;
            if (g_have_target && !memcmp(a, g_target, 6)) continue;
            if (g_switch_req && !memcmp(a, g_switch_addr, 6)) continue;
            age = acl_track_request_age(a, now);
            if (age < 5000 || age >= ACL_REQ_PENDING_MS || acl_track_handle(a)) continue;
            log_line("conn-req: nobody took a call for %ld ms -> turning it down", age);
            btlink_reject_request(hci, a, i < g_npaired ? 0x0D : 0x0F);
        }
    }
}

/* Never leave a saved headset's call unanswered (it blocks our pages to it
 * with 0x0b until the controller times it out, ~25 s). One the user just
 * disconnected by hand is turned down; any other is accepted and connected.
 * Other devices (pads) are left to the system. 1 = link handed out. */
static int answer_saved_calls(hci_t hci, headset_ini *ini, btlink **linkp, unsigned *psm)
{
    int i, take = 0;
    long now = now_ms();
    for (i = 0; i < hb_forgot_count(); i++) {        /* forgotten: not until paired again */
        const unsigned char *fa = hb_forgot_at(i);
        long age = acl_track_request_age(fa, now);
        if (age >= 0 && age < ACL_REQ_PENDING_MS && !acl_track_handle(fa))
            btlink_reject_request(hci, fa, 0x0F);
    }
    for (i = 0; i < g_npaired; i++) {
        long age = acl_track_request_age(g_paired[i].addr, now);
        if (age < 0 || age >= ACL_REQ_PENDING_MS || acl_track_handle(g_paired[i].addr)) continue;
        if (case_settling(g_paired[i].addr)) {
            btlink_reject_request(hci, g_paired[i].addr, 0x0D);
            continue;
        }
        if (hb_dropped_recent(&g_dropped, g_paired[i].addr, now, HB_DROPPED_MS)) {
            accept_drop(hci, g_paired[i].addr);
            continue;
        }
        if (held_now(g_paired[i].addr, now)) {
            btlink_reject_request(hci, g_paired[i].addr, 0x0D);
            continue;
        }
        take = 1;
    }
    if (!take) return 0;
    return listen_any_saved(hci, ini, linkp, psm, 2500);
}

/* Reconnect with a saved key (no pairing). 1 = link ready. */
/* Background page target: the next saved device in turn (autopick.c).
 * Falls back to the current headset when the saved list is empty. Fills
 * pos/cnt for the log. 1 = cand is set. */
static int autopick_saved(const headset_ini *cur, int *cursor, headset_ini *cand, int *pos, int *cnt)
{
    hb_ap_dev d[PAIRED_MAX];
    int i, k;
    if (g_npaired <= 0) {
        if (!cur->ok || held(cur->addr)) return 0;
        *cand = *cur;
        *pos = *cnt = 1;
        return 1;
    }
    memset(d, 0, sizeof d);
    for (i = 0; i < g_npaired && i < PAIRED_MAX; i++) {
        d[i].ok = 1;                          /* paired.ini only keeps keyed entries */
        d[i].held = held(g_paired[i].addr);
        d[i].blocked = hb_block_has(g_paired[i].addr);
        d[i].settling = case_settling(g_paired[i].addr);
    }
    k = hb_autopick_next(d, i, cursor);
    if (k < 0) return 0;
    *cand = g_paired[k];
    cand->ok = cand->have_addr = 1;
    *cnt = hb_autopick_count(d, i);
    *pos = 0;
    {
        int j;
        for (j = 0; j <= k; j++)
            if (d[j].ok && !d[j].held && !d[j].blocked && !d[j].settling) (*pos)++;
    }
    return 1;
}

static int try_saved(hci_t hci, headset_ini *ini, btlink **linkp, unsigned *psm, int timeout_ms)
{
    int r, held_elsewhere;
    if (!ini->ok) return 0;
    log_choice("reconnecting saved", ini);
    if (g_user_connect) {
        note_event("Calling %s", ini->name[0] ? ini->name : "the headset");
        write_status("connecting %s", ini->name[0] ? ini->name : "-");
        ctl_set_state("connecting", ini->name);
    } else {
        write_status("disconnected waiting for %s", ini->name[0] ? ini->name : "-");
        ctl_set_state("disconnected", ini->name);
    }
    {
        unsigned char prev[6];
        int had;
        memcpy(prev, g_target, 6);
        had = set_target(ini->addr);
        r = connect_and_probe(hci, ini, linkp, psm, timeout_ms);
        set_target(had ? prev : NULL);
    }
    if (r == 1) {
        remember_device(ini);
        if (press_is_for(ini->addr)) {        /* a second press of it: already done */
            hb_cmd c;
            (void)poll_cmd(&c, ini);
        }
        return 1;
    }
    log_line("select: saved device did not answer (%s)", conn_fail_label(r));
    if (g_user_connect && r != -1 && r != -2 &&
        hb_dropped_recent(&g_dropped, ini->addr, now_ms(), HB_DROPPED_PAGE_MS)) {
        /* We left it a moment ago and it does not answer pages: some
         * (Xbox Wireless Headset) only come back by calling in. Listen for
         * it a while, then ask for a power cycle. */
        const char *nm = ini->name[0] ? ini->name : "the headset";
        int ok;
        unsigned char prev[6];
        int had;
        log_line("select: %s left a moment ago, listening %d s for it to connect in", nm, HB_DROPPED_LISTEN_MS / 1000);
        memcpy(prev, g_target, 6);
        had = set_target(ini->addr);
        ok = listen_saved(hci, ini, linkp, psm, HB_DROPPED_LISTEN_MS);
        set_target(had ? prev : NULL);
        (void)woke_up();
        if (ok) {
            remember_device(ini);
            return 1;
        }
        if (cmd_waiting() || hb_stop_requested()) return 0;   /* stopped by a press, not a timeout */
        note_event("Turn %s off and on to reconnect", nm);
        set_why("powercycle");
        return 0;
    }
    /* 0x0b with no link of ours and not one we left a moment ago: another
     * host (the console's own stack) holds it. Never on a USB adapter: it is
     * ours alone, the console's stack is not on it. */
    held_elsewhere = btlink_last_connect_fail() == 0x0B && !hci_usb_is_external() && !acl_track_handle(ini->addr) &&
                     !hb_dropped_recent(&g_dropped, ini->addr, now_ms(), HB_DROPPED_PAGE_MS);
    if (g_user_connect) {
        const char *nm = ini->name[0] ? ini->name : "headset";
        int f = btlink_last_connect_fail();
        if (r == -1) note_event("%s is not an audio headset", nm);
        else if (r == -2) note_event("%s hung up right after connecting", nm);
        else if (f == 0x04) note_event("%s did not answer. Is it off, in its case or too far?", nm);
        else if (f == 0x0B && held_elsewhere) {
            note_event("%s is connected to the PS5 itself", nm);
            note_event("Turn %s off and on, then press Connect", nm);
        } else if (f == 0x0B) note_event("%s is busy. Try again in a few seconds", nm);
        else if (f == BTLINK_FAIL_OWN_LINK) note_event("%s answered but did not finish connecting. Press Connect again", nm);
        else note_event("Could not connect to %s", nm);
    }
    if (btlink_last_connect_fail() == 0x04) set_why("timeout");
    else if (held_elsewhere) {
        /* Not a moment's wait: paging again only repeats it. No more
         * background pages until it calls in or the user presses Connect. */
        set_why("powercycle");
        g_bg_pages = HB_AUTO_PAGES > HB_RE_PAGES ? HB_AUTO_PAGES : HB_RE_PAGES;
    }
    else if (btlink_last_connect_fail() == 0x0B) set_why("held");
    else set_why("failed");
    return 0;
}

/* Tries every saved headset, most recently used first (the list order).
 * Stops early when the page sends a command (left in g_pending). */
static int try_all_saved(hci_t hci, headset_ini *ini, btlink **linkp, unsigned *psm,
                         int first_ms, int rest_ms)
{
    int i, n = g_npaired;
    headset_ini order[PAIRED_MAX];
    memcpy(order, g_paired, sizeof order);
    for (i = 0; i < n && !hb_stop_requested(); i++) {
        headset_ini cand = order[i];
        hb_cmd c;
        cand.ok = cand.have_addr = 1;
        if (held(cand.addr)) {
            if (!g_user_connect) {
                log_line("rotation: skip \"%s\" (disconnected by hand)", cand.name);
                continue;
            }
            hold_clear(cand.addr);       /* Reconnect was pressed: page it anyway */
        }
        if (want_blocks(cand.addr)) {
            log_line("rotation: skip \"%s\" (another device was just picked)", cand.name);
            continue;
        }
        if (paired_find(g_paired, g_npaired, cand.addr) < 0) continue;   /* forgotten meanwhile */
        log_line("rotation: %d/%d \"%s\"", i + 1, n, cand.name);
        if (try_saved(hci, &cand, linkp, psm, i ? rest_ms : first_ms)) {
            *ini = cand;
            keep_identity(ini);
            if (!headset_ini_save(ini)) log_line("saved: cannot write headset.ini");
            publish_saved(ini);
            return 1;
        }
        if (poll_cmd(&c, ini)) { g_pending = c; return 0; }
    }
    return 0;
}

/* Acts on a pick (address, list index) from the page. */
static int try_pick(a2dp_session *asess, hci_t hci, const hb_cmd *c,
                    const a2dp_inq_dev *found, const int *order, int n,
                    headset_ini *ini, btlink **linkp, unsigned *psm)
{
    a2dp_inq_dev pick;
    int i;
    g_user_connect = 1;
    memset(&pick, 0, sizeof pick);
    if (hb_block_has(c->kind == CMD_INDEX && c->index >= 0 && c->index < n ? found[order[c->index]].addr : c->addr)) {
        log_line("select: that address is on the blocklist - not connecting");
        write_status("error %s -", conn_fail_label(0));
        return 0;
    }
    if (c->kind == CMD_INDEX) {
        if (c->index < 0 || c->index >= n) return 0;
        pick = found[order[c->index]];
        want_device(pick.addr);
        hold_clear(pick.addr);
    } else {
        want_device(c->addr);
        hold_clear(c->addr);
        hb_forgot_clear(c->addr);
        int s = paired_find(g_paired, g_npaired, c->addr);
        if (s >= 0) {                              /* already paired: use the key */
            use_saved(s, ini);
            if (try_saved(hci, ini, linkp, psm, HB_PAGE_MS)) return 1;   /* one attempt */
            write_status("error %s %s", conn_fail_label(0), ini->name[0] ? ini->name : "-");
            log_line("select: saved device did not connect — is it on?");
            return 0;
        }
        for (i = 0; i < n; i++)
            if (!memcmp(found[order[i]].addr, c->addr, 6)) pick = found[order[i]];
        if (memcmp(pick.addr, c->addr, 6) || hb_dev_rank(pick.cod, pick.name) < 0) {
            /* #34: not in the last scan as an audio sink (class unknown or a
             * pad): never page / pair it. */
            log_line("select: refusing a device that is not a known audio sink");
            write_status("error %s -", conn_fail_label(0));
            return 0;
        }
    }
    publish_saved(NULL);                           /* the old one is no longer current */
    ctl_set_state("connecting", pick.name[0] ? pick.name : NULL);
    return try_device(asess, hci, &pick, ini, linkp, psm);
}

/* Chooser: scan, publish devices.json, act on the page's commands. The
 * saved headset (if any) is retried every RETRY_SAVED_S and on Reconnect. */
static int discover_and_select(a2dp_session *asess, hci_t hci, headset_ini *ini,
                               btlink **linkp, unsigned *psm, int scan_now)
{
    a2dp_inq_dev found[A2DP_INQ_MAX];
    int order[A2DP_INQ_MAX];
    int nfound = 0, ncand = 0;
    long t_end = now_ms() + SELECT_WAIT_S * 1000L, t_keep_err = -100000;
    long scan_until = 0;                   /* a Scan press searches for SCAN_WINDOW_S */
    hb_cmd c;

    if (scan_now) {
        seen_clear();
        a2dp_scan_evmask_sent = 0;
        scan_until = now_ms() + SCAN_WINDOW_S * 1000L;
        a2dp_scan_deadline_ms = scan_until;
    } else {
        if (now_ms() - t_keep_err > 10000 && strncmp(g_ctl.detail, "error", 5)) {
            write_status("disconnected");
            ctl_set_state("disconnected", NULL);
        }
        if (g_nseen) {                     /* keep the last list on the page */
            nfound = g_nseen;
            memcpy(found, g_seen, sizeof g_seen);
            ncand = a2dp_rank_sinks(found, nfound, NULL, order, A2DP_INQ_MAX);
        }
    }
    if (!ini->ok) notify("HearBridge: choose a device\nPut it in pairing mode");
    while (now_ms() < t_end) {
        int disc;
        if (hb_stop_requested()) return 0;
        if (transport_dead(hci)) {
            log_line("select: Bluetooth device went away");
            return 0;
        }
        CTL_LOCK(&g_ctl);
        disc = g_ctl.req_disconnect;
        g_ctl.req_disconnect = 0;
        CTL_UNLOCK(&g_ctl);
        if (disc) {                       /* Disconnect pressed: stop, stay idle */
            log_line("select: stopped by Disconnect");
            return 0;
        }
        bg_tick(ini);
        if (now_ms() < scan_until && !cmd_waiting()) {
            a2dp_inq_dev got[A2DP_INQ_MAX];
            int ngot = 0;
            if (now_ms() - t_keep_err > 10000) write_status("scanning");
            memset(got, 0, sizeof got);
            if (!a2dp_inquiry(asess, got, A2DP_INQ_MAX, &ngot)) {
                if (hb_stop_requested()) return 0;
                write_status("error inquiry-failed");
                return 0;
            }
            /* Full or cut short: everything seen goes into devices.json. */
            ncand = seen_publish(got, ngot, found, order, &nfound);
            /* Inquiries are chained for the whole window ("scanning"),
             * then the list stays and the page shows Not connected. */
            if (!hb_scan_slots_left(scan_until, now_ms())) {   /* no room for another inquiry: done */
                scan_until = 0;
                a2dp_scan_deadline_ms = 0;
                log_line("scan: finished (%d device(s) listed)", ncand);
                if (now_ms() - t_keep_err > 10000) write_status("waiting-selection %d", ncand);
            }
        }
        {
            int go;
            CTL_LOCK(&g_ctl);
            go = g_ctl.req_connect;
            g_ctl.req_connect = 0;
            if (go) g_ctl.paused = 0;
            CTL_UNLOCK(&g_ctl);
            if (go && !cmd_waiting()) {
                /* plain Connect: the current (or most recent) saved device, once */
                headset_ini cand = *ini;
                if (!cand.ok && g_npaired) { cand = g_paired[0]; cand.ok = cand.have_addr = 1; }
                if (cand.ok) {
                    g_user_connect = 1;
                    hold_clear(cand.addr);
                    if (try_saved(hci, &cand, linkp, psm, HB_PAGE_MS)) {
                        *ini = cand;
                        keep_identity(ini);
            if (!headset_ini_save(ini)) log_line("saved: cannot write headset.ini");
                        publish_saved(ini);
                        g_user_connect = 0;
                        return 1;
                    }
                    g_user_connect = 0;
                    write_status("error %s %s", conn_fail_label(0), cand.name[0] ? cand.name : "-");
                    t_keep_err = now_ms();
                }
            }
        }
        if (poll_cmd(&c, ini)) {
            int ok = 0;
            if (c.kind != CMD_SCAN) { scan_until = 0; a2dp_scan_deadline_ms = 0; }
            t_end = now_ms() + SELECT_WAIT_S * 1000L;
            if (c.kind == CMD_SCAN) {
                seen_clear();
                a2dp_scan_evmask_sent = 0;
                scan_until = now_ms() + SCAN_WINDOW_S * 1000L;
        a2dp_scan_deadline_ms = scan_until;
                continue;
            }
            g_user_connect = 1;
            if (c.kind == CMD_RECONNECT) ok = try_all_saved(hci, ini, linkp, psm, HB_PAGE_MS, HB_PAGE_MS);
            else ok = try_pick(asess, hci, &c, found, order, ncand, ini, linkp, psm);
            if (ok) return 1;
            if (c.kind != CMD_ADDR) write_status("waiting-selection %d", ncand);
            else t_keep_err = now_ms();
        }
        if (!cmd_waiting()) {
            idle_pump(hci, 100);
            /* A saved headset calling in while the list is up (power on,
             * or the Xbox calling back after it hung up on our page). */
            if (answer_saved_calls(hci, ini, linkp, psm)) return 1;
        }
    }
    log_line("select: no choice within %d s", SELECT_WAIT_S);
    write_status("error selection-timeout");
    return 0;
}

/* Soft ~440 Hz triangle (no libm) into interleaved stereo s16; amp=0 → silence. */
static void fill_tone_s16(int16_t *out, int frames, int sample_rate,
                          double *phase, float amp)
{
    int i;
    /* phase in [0,1); step ≈ 440/sample_rate */
    double step = 440.0 / (double)(sample_rate > 0 ? sample_rate : 48000);
    int16_t s;

    if (amp < 0.f) amp = 0.f;
    if (amp > 0.4f) amp = 0.4f;
    for (i = 0; i < frames; i++) {
        float v = 0.f;
        if (amp > 0.f) {
            /* triangle: 0..0.5 → -1..+1, 0.5..1 → +1..-1 */
            double ph = *phase;
            float tri = ph < 0.5 ? (float)(ph * 4.0 - 1.0)
                                 : (float)(3.0 - ph * 4.0);
            v = tri * amp;
        }
        {
            int sample = (int)(v * 32767.f);
            if (sample > 32767) sample = 32767;
            if (sample < -32768) sample = -32768;
            s = (int16_t)sample;
        }
        out[i * 2] = s;
        out[i * 2 + 1] = s;
        *phase += step;
        if (*phase >= 1.0) *phase -= 1.0;
    }
}

/* sin(2*pi*x) for x in [0,1) without libm (odd polynomial, |err| < 1e-6). */
static double sin_turns(double x)
{
    double t, t2;
    x -= (double)(long)x;
    if (x < 0) x += 1.0;
    /* fold to [-0.25, 0.25] turns */
    if (x > 0.75) x -= 1.0;
    else if (x > 0.25) x = 0.5 - x;
    t = x * 6.283185307179586;
    t2 = t * t;
    return t * (1 - t2 / 6 * (1 - t2 / 20 * (1 - t2 / 42 * (1 - t2 / 72 *
           (1 - t2 / 110)))));
}

/* 1 kHz sine at -6 dBFS (0.5 full scale), both channels. */
static void fill_sine_1k(int16_t *out, int frames, int sample_rate, double *phase)
{
    double step = 1000.0 / (double)(sample_rate > 0 ? sample_rate : 48000);
    int i;
    for (i = 0; i < frames; i++) {
        int16_t v = (int16_t)(sin_turns(*phase) * 16383.0);
        out[i * 2] = out[i * 2 + 1] = v;
        *phase += step;
        if (*phase >= 1.0) *phase -= 1.0;
    }
}

static int file_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

static void set_why(const char *key)
{
    CTL_LOCK(&g_ctl);
    snprintf(g_ctl.why, sizeof g_ctl.why, "%s", key ? key : "");
    CTL_UNLOCK(&g_ctl);
}

static void ctl_set_state(const char *st, const char *dev)
{
    CTL_LOCK(&g_ctl);
    snprintf(g_ctl.state, sizeof g_ctl.state, "%s", st);
    if (!strcmp(st, "streaming")) g_ctl.why[0] = 0;
    if (dev) snprintf(g_ctl.device, sizeof g_ctl.device, "%s", dev);
    if (strcmp(st, "streaming")) ctl_clear_link(&g_ctl, !strcmp(st, "paused"));
    CTL_UNLOCK(&g_ctl);
}

/* Base gain percent from GAIN_PATH; default 250 (middle) when absent. */
static int read_gain_pct(void)
{
    FILE *f = fopen(GAIN_PATH, "r");
    char buf[32];
    int pct = -1;
    if (f) {
        if (fgets(buf, sizeof buf, f)) pct = gain_parse_pct(buf);
        fclose(f);
    }
    return pct < 0 ? HB_GAIN_DEFAULT_PCT : pct;
}

/* Earbud next / previous changes volume: on unless the file says 0. */
static int read_key_vol(void)
{
    FILE *f = fopen(KEYVOL_PATH, "r");
    char buf[8] = "";
    if (f) { if (!fgets(buf, sizeof buf, f)) buf[0] = 0; fclose(f); }
    return buf[0] != '0';
}

static void write_key_vol(int on)
{
    FILE *f = fopen(KEYVOL_PATH ".tmp", "w");
    if (!f) return;
    fputs(on ? "1\n" : "0\n", f);
    fclose(f);
    rename(KEYVOL_PATH ".tmp", KEYVOL_PATH);
}

/* Auto-reconnect on startup (USB adapter only): on unless the file says 0. */
static int read_auto_connect(void)
{
    FILE *f = fopen(AUTOCONN_PATH, "r");
    char buf[8] = "";
    if (f) { if (!fgets(buf, sizeof buf, f)) buf[0] = 0; fclose(f); }
    return buf[0] != '0';
}

static void write_auto_connect(int on)
{
    FILE *f = fopen(AUTOCONN_PATH ".tmp", "w");
    if (!f) return;
    fputs(on ? "1\n" : "0\n", f);
    fclose(f);
    rename(AUTOCONN_PATH ".tmp", AUTOCONN_PATH);
}

static void write_gain_pct(int pct)
{
    char buf[16];
    FILE *f = fopen(GAIN_PATH ".tmp", "w");
    if (!f) return;
    gain_format(pct, buf, sizeof buf);
    fputs(buf, f);
    fclose(f);
    rename(GAIN_PATH ".tmp", GAIN_PATH);
}


/* Per-headset settings (hsprefs.h) of the headset in use. */
static hb_prefs g_prefs;
static unsigned char g_prefs_addr[6];
static int g_prefs_have;
/* Per-game profile in use (gameprof.h): "" none. While one is on, page
 * edits of EQ / boost / headset volume stay live (Save for this game keeps
 * them) and do not overwrite the headset's own settings. */
static hb_games g_games;
static char g_game_applied[16];
static hb_game g_game_on;       /* copy of the profile on now (valid while g_game_applied[0]) */
static void games_migrate_locked(void);

/* Page values -> g_prefs. Caller holds the lock. */
static void prefs_from_ctl(void)
{
    g_prefs.codec = g_ctl.codec_pref;
    g_prefs.ldac_q = g_ctl.ldac_q;
    g_prefs.latency_ms = g_ctl.latency_ms;
    g_prefs.lat_auto = g_ctl.latency_auto != 0;
    if (g_game_applied[0]) return;     /* EQ and night belong to the game profile now */
    g_prefs.night = g_ctl.night;
    g_prefs.eq_on = g_ctl.eq_on;
    memcpy(g_prefs.eq_db, g_ctl.eq_db, sizeof g_prefs.eq_db);
    /* gain is not copied: only a slider move / Clean sound sets it
     * (persist_gain_if_dirty), so no other headset's gain lands here. */
}

/* Page values <- g_prefs. Caller holds the lock. */
static void prefs_to_ctl(void)
{
    g_ctl.codec_pref = g_prefs.codec;
    g_ctl.ldac_q = g_prefs.ldac_q;
    g_ctl.latency_ms = hb_latency_clamp(g_prefs.latency_ms);
    g_ctl.latency_auto = hb_prefs_lat_auto(&g_prefs);
    g_ctl.night = g_prefs.night;
    g_ctl.eq_on = g_prefs.eq_on;
    memcpy(g_ctl.eq_db, g_prefs.eq_db, sizeof g_ctl.eq_db);
    g_ctl.eq_seq++;
    g_ctl.gain_pct = hb_prefs_gain(&g_prefs);   /* the user's, else 250 */
}

static void persist_gain_if_dirty(void);

static void prefs_forget(const unsigned char addr[6])
{
    char path[160];
    hb_prefs_path(HB_PREFS_DIR, addr, path, (int)sizeof path);
    if (unlink(path) == 0) log_line("prefs: settings of the forgotten headset deleted");
    if (g_prefs_have && !memcmp(addr, g_prefs_addr, 6)) g_prefs_have = 0;   /* nothing saved back */
}

static void prefs_save(void)
{
    if (!g_prefs_have) return;
    if (hb_prefs_save(HB_PREFS_DIR, g_prefs_addr, &g_prefs))
        log_line("prefs: saved for this headset (codec %s, latency %d ms, EQ %s %d/%d/%d/%d/%d dB)",
                 hb_codec_key(g_prefs.codec), g_prefs.latency_ms, g_prefs.eq_on ? "on" : "off", g_prefs.eq_db[0], g_prefs.eq_db[1], g_prefs.eq_db[2],
                 g_prefs.eq_db[3], g_prefs.eq_db[4]);
    else
        log_line("prefs: cannot write %s", HB_PREFS_DIR);
}

/* A headset is connecting: its own settings, or (first time) what the page
 * shows now, which then becomes its settings. */
static void prefs_attach(const unsigned char addr[6])
{
    hb_prefs p;
    hb_prefs_default(&p);
    if (g_prefs_have && !memcmp(addr, g_prefs_addr, 6)) return;
    persist_gain_if_dirty();          /* a pending slider move belongs to the previous one */
    memcpy(g_prefs_addr, addr, 6);
    g_prefs_have = 1;
    CTL_LOCK(&g_ctl);
    games_migrate_locked();            /* profiles from before per-headset: this headset's */
    CTL_UNLOCK(&g_ctl);
    if (hb_prefs_load(HB_PREFS_DIR, addr, &p)) {
        g_prefs = p;
        CTL_LOCK(&g_ctl);
        prefs_to_ctl();
        g_ctl.prefs_dirty = 0;
        CTL_UNLOCK(&g_ctl);
        log_line("prefs: loaded for this headset (codec %s, latency %d ms, gain %d%%%s)",
                 hb_codec_key(g_prefs.codec), g_prefs.latency_ms, hb_prefs_gain(&g_prefs),
                 g_prefs.gain_user ? " set by you" : " default");
    } else {
        g_prefs = p;
        CTL_LOCK(&g_ctl);
        prefs_from_ctl();
        /* No file yet: 200 ms, even if the page was still on the old 1 s mode.
         * A value already saved above is left alone. */
        hb_prefs_new_headset(&g_prefs);
        g_ctl.latency_ms = g_prefs.latency_ms;
        g_ctl.latency_auto = g_prefs.lat_auto = 1;   /* adaptive for a new headset */
        g_ctl.gain_pct = hb_prefs_gain(&g_prefs);   /* not set for it yet: 250 */
        CTL_UNLOCK(&g_ctl);
        prefs_save();
    }
}

/* Gain and per-headset settings (codec, latency, EQ) changed from the page:
 * write them down. */
static void persist_gain_if_dirty(void)
{
    int pct = -1, prefs = 0, kv = -1, ac = -1;
    CTL_LOCK(&g_ctl);
    if (g_ctl.key_vol_dirty) { kv = g_ctl.key_vol; g_ctl.key_vol_dirty = 0; }
    if (g_ctl.auto_connect_dirty) { ac = g_ctl.auto_connect; g_ctl.auto_connect_dirty = 0; }
    if (g_ctl.gain_dirty) {
        pct = g_ctl.gain_pct;
        g_ctl.gain_dirty = 0;
        if (g_prefs_have && !g_game_applied[0]) {   /* the user moved it for this headset */
            g_prefs.gain_pct = pct;
            g_prefs.gain_user = 1;
            prefs = 1;
        }
    }
    if (g_ctl.prefs_dirty) { prefs_from_ctl(); prefs = 1; g_ctl.prefs_dirty = 0; }
    CTL_UNLOCK(&g_ctl);
    if (prefs) prefs_save();
    if (kv >= 0) {
        write_key_vol(kv);
        log_line("avrcp: earbud next / previous %s", kv ? "change the volume" : "stay track keys");
    }
    if (ac >= 0) {
        write_auto_connect(ac);
        log_line("startup: auto-reconnect on USB adapter %s", ac ? "on" : "off");
    }
    if (pct >= 0) {
        write_gain_pct(pct);
        log_line("volume: base gain %d%% saved", pct);
    }
}

static void note_event(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* ---- per-game profiles -------------------------------------------- */

static void games_load(void)
{
    static char buf[HB_GPROF_MAX * 200];
    FILE *f = fopen(HB_GAMES_PATH, "r");
    size_t n = 0;
    if (f) {
        n = fread(buf, 1, sizeof buf - 1, f);
        fclose(f);
    }
    buf[n] = 0;
    hb_games_parse(&g_games, buf);
    games_migrate_locked();
}

static void games_save(void)
{
    static char buf[HB_GPROF_MAX * 200];
    int n = hb_games_format(&g_games, buf, (int)sizeof buf);
    FILE *f;
    if (n <= 0 || !(f = fopen(HB_GAMES_PATH ".tmp", "w"))) {
        log_line("game: cannot write %s", HB_GAMES_PATH);
        return;
    }
    fwrite(buf, 1, (size_t)n, f);
    fclose(f);
    rename(HB_GAMES_PATH ".tmp", HB_GAMES_PATH);
}

/* Profiles saved before they were per headset (no "hs=") belong to the
 * headset in use, once one is known. Caller holds the lock. */
static int g_games_dirty;      /* games.txt to be written (outside the lock) */
static void games_migrate_locked(void)
{
    int n;
    if (!g_prefs_have) return;
    n = hb_games_migrate(&g_games, g_prefs_addr);
    if (n) {
        log_line("game: %d profile(s) from before per-headset profiles moved to this headset", n);
        g_games_dirty = 1;
    }
}

/* Saved games for the page's Games list, with the headsets each one has a
 * profile for. Caller holds the lock. */
static void games_publish_locked(void)
{
    int idx[HB_GAME_MAX], n = hb_games_list(&g_games, idx, HB_GAME_MAX), i, j;
    g_ctl.games_n = n < 32 ? n : 32;
    for (i = 0; i < g_ctl.games_n; i++) {
        const hb_game *top = &g_games.g[idx[i]];
        int k = 0;
        snprintf(g_ctl.games_id[i], sizeof g_ctl.games_id[i], "%s", top->id);
        g_ctl.games_name[i][0] = 0;
        for (j = 0; j < g_games.n && k < 4; j++) {
            const hb_game *g = &g_games.g[j];
            int pi;
            if (strcmp(g->id, top->id)) continue;
            if (!g_ctl.games_name[i][0] && g->name[0])
                snprintf(g_ctl.games_name[i], sizeof g_ctl.games_name[i], "%s", g->name);
            if (!g->has_hs) continue;
            memcpy(g_ctl.games_hs[i][k], g->hs, 6);
            pi = paired_find(g_paired, g_npaired, g->hs);
            snprintf(g_ctl.games_hsname[i][k], sizeof g_ctl.games_hsname[i][k], "%s",
                     pi >= 0 && g_paired[pi].name[0] ? g_paired[pi].name : "");
            g_ctl.games_hs_cur[i][k] = g_prefs_have && !memcmp(g->hs, g_prefs_addr, 6);
            k++;
        }
        g_ctl.games_hs_n[i] = k;
    }
}

/* The headset's own EQ / boost / night / volume back (game closed or
 * forgotten). Caller holds the lock. */
static void game_restore_locked(void)
{
    if (!g_prefs_have) return;
    g_ctl.eq_on = g_prefs.eq_on;
    memcpy(g_ctl.eq_db, g_prefs.eq_db, sizeof g_ctl.eq_db);
    g_ctl.eq_seq++;
    g_ctl.gain_pct = hb_prefs_gain(&g_prefs);
    g_ctl.night = g_prefs.night;
    g_ctl.req_hs_volume = hb_prefs_hs_volume(&g_prefs);
}

/* A profile onto the live sound. Caller holds the lock. */
static void game_apply_locked(const hb_game *g)
{
    g_ctl.eq_on = g->eq_on;
    memcpy(g_ctl.eq_db, g->eq_db, sizeof g_ctl.eq_db);
    g_ctl.eq_seq++;
    g_ctl.gain_pct = g->gain_pct;
    if (g->night >= 0) g_ctl.night = g->night;
    if (g->hs_vol >= 0) g_ctl.req_hs_volume = g->hs_vol;
    g_game_on = *g;
    snprintf(g_game_applied, sizeof g_game_applied, "%s", g->id);
}

static void hs_label(const unsigned char a[6], char *out, int max)
{
    int pi = paired_find(g_paired, g_npaired, a);
    if (pi >= 0 && g_paired[pi].name[0]) snprintf(out, (size_t)max, "%s", g_paired[pi].name);
    else snprintf(out, (size_t)max, "%02X:%02X:%02X", a[3], a[4], a[5]);
}

/* Running game changed, or Save / Update / Remove on the page. Once a
 * second. Profiles are per game and per headset: the headset in use gets
 * its own and nothing else (no profile from another headset). */
static void game_tick(void)
{
    char id[16], name[HB_GAME_NAME], drop[16], dname[HB_GAME_NAME], hsg[16], hsn[40], from[32];
    unsigned char hsa[6];
    const unsigned char *cur;
    int req, act, gi, dropped = 0, hsdo, hs_dropped = 0, picked = 0, own_dropped = 0, save;
    CTL_LOCK(&g_ctl);
    cur = g_prefs_have ? g_prefs_addr : NULL;
    snprintf(drop, sizeof drop, "%s", g_ctl.req_game_drop);
    g_ctl.req_game_drop[0] = 0;
    dname[0] = 0;
    if (drop[0] && (gi = hb_games_find(&g_games, drop)) >= 0) {
        snprintf(dname, sizeof dname, "%s", g_games.g[gi].name);
        hb_games_drop(&g_games, drop);
        if (!strcmp(g_game_applied, drop)) game_restore_locked();
        if (!strcmp(g_game_applied, drop)) g_game_applied[0] = 0;
        dropped = 1;
    }
    /* one headset's profile: forget it, or use it now */
    snprintf(hsg, sizeof hsg, "%s", g_ctl.req_game_hs);
    memcpy(hsa, g_ctl.req_game_hs_addr, 6);
    hsdo = g_ctl.req_game_hs_do;
    g_ctl.req_game_hs[0] = 0;
    g_ctl.req_game_hs_do = 0;
    hsn[0] = 0;
    if (hsdo && hsg[0]) hs_label(hsa, hsn, (int)sizeof hsn);
    if (hsdo == 1 && hsg[0] && (gi = hb_games_find_hs(&g_games, hsg, hsa)) >= 0) {
        int was_on = !strcmp(g_game_applied, hsg) && g_game_on.has_hs && !memcmp(g_game_on.hs, hsa, 6);
        snprintf(dname, sizeof dname, "%s", g_games.g[gi].name);
        hb_games_drop_hs(&g_games, hsg, hsa);
        if (was_on) g_game_applied[0] = 0;   /* the next one (or the usual sound) below */
        if (was_on) game_restore_locked();       /* no borrowing: own sound back */
        hs_dropped = 1;
    } else if (hsdo == 2 && hsg[0] && !strcmp(hsg, g_ctl.game_id) &&
               (gi = hb_games_find_hs(&g_games, hsg, hsa)) >= 0) {
        hb_game pick = g_games.g[gi];
        game_apply_locked(&pick);
        picked = 1;
    }
    snprintf(id, sizeof id, "%s", g_ctl.game_id);
    snprintf(name, sizeof name, "%s", g_ctl.game_name);
    req = g_ctl.req_game;
    g_ctl.req_game = 0;
    if (req == 1 && id[0]) {
        hb_game g;
        memset(&g, 0, sizeof g);
        snprintf(g.id, sizeof g.id, "%s", id);
        snprintf(g.name, sizeof g.name, "%s", name);
        g.eq_on = g_ctl.eq_on;
        memcpy(g.eq_db, g_ctl.eq_db, sizeof g.eq_db);
        g.gain_pct = g_ctl.gain_pct;
        g.hs_vol = g_ctl.hs_volume;
        g.night = g_ctl.night ? 1 : 0;
        if (cur) { g.has_hs = 1; memcpy(g.hs, cur, 6); }
        hb_games_put(&g_games, &g);
        g_game_on = g;
        snprintf(g_game_applied, sizeof g_game_applied, "%s", id);
    } else if (req == 2 && id[0]) {
        /* Remove: only this headset's own profile. A headset borrowing
         * another headset's profile has nothing to remove here, and the
         * other headsets keep theirs (the per-headset chips delete those). */
        int was = !strcmp(g_game_applied, id);
        own_dropped = cur && hb_games_drop_hs(&g_games, id, cur);
        if (own_dropped && was) g_game_applied[0] = 0;
        if (own_dropped && was) game_restore_locked();
    }
    /* Only this headset's own profile. A headset without one for this
     * game keeps its own settings: nothing is borrowed from another
     * headset (the Coral CM835 got the WF-1000XM6's Sonic profile). */
    gi = cur && id[0] ? hb_games_find_hs(&g_games, id, cur) : -1;
    act = picked ? HB_GAME_KEEP : hb_game_decide(g_game_applied, id, gi >= 0);
    if (act == HB_GAME_APPLY) {
        hb_game g = g_games.g[gi];
        game_apply_locked(&g);
    } else if (act == HB_GAME_RESTORE) {
        game_restore_locked();
        g_game_applied[0] = 0;
    }
    g_ctl.game_profile = gi >= 0;
    g_ctl.game_active = g_game_applied[0] != 0;
    /* whose profile is on, and does the sound still match this headset's own */
    g_ctl.game_from[0] = 0;
    if (g_game_applied[0] && g_game_on.has_hs && !(cur && !memcmp(g_game_on.hs, cur, 6)))
        hs_label(g_game_on.hs, g_ctl.game_from, (int)sizeof g_ctl.game_from);
    {
        int own = id[0] ? hb_games_find_hs(&g_games, id, cur) : -1;
        g_ctl.game_exact = own >= 0 && g_game_applied[0] && !g_ctl.game_from[0];
        g_ctl.game_dirty = id[0] && (own < 0 ||
            hb_game_differs(&g_games.g[own], g_ctl.eq_on, g_ctl.eq_db, g_ctl.gain_pct, g_ctl.night));
    }
    games_publish_locked();
    snprintf(from, sizeof from, "%s", g_ctl.game_from);
    save = req || dropped || hs_dropped || g_games_dirty;
    g_games_dirty = 0;
    CTL_UNLOCK(&g_ctl);
    if (save) games_save();
    if (dropped) note_event("Game profile removed (%s)", dname[0] ? dname : drop);
    if (hs_dropped) note_event("Game profile removed (%s on %s)", dname[0] ? dname : hsg, hsn);
    if (picked) note_event("Using the %s profile of this game", hsn);
    if (req == 1) note_event("Saved for %s", name[0] ? name : id);
    if (req == 2 && own_dropped) note_event("Game profile removed (%s)", name[0] ? name : id);
    if (act == HB_GAME_APPLY && !req) {
        if (from[0]) note_event("Game sound on for %s (from %s)", name[0] ? name : id, from);
        else note_event("Game sound on for %s", name[0] ? name : id);
    }
    if (act == HB_GAME_RESTORE && !req) note_event("Game closed, your usual sound is back");
}

/* Polls the running game every 3 s (read only), off the stream loop. */
static pthread_t g_game_thr;
static int g_game_thr_up;
static volatile int g_game_quit;

/* Rest mode watcher: polls the system's rest request every 250 ms. */
static pthread_t g_rest_thr;
static int g_rest_thr_up;
static void *rest_thread(void *arg)
{
    hb_rest r;
    long pm = now_ms(), pw = wall_ms();
    (void)arg;
    hb_rest_init(&r);
    CTL_LOCK(&g_ctl);
    g_ctl.rest_watch = hb_rest_sys_avail();
    CTL_UNLOCK(&g_ctl);
    if (!g_ctl.rest_watch) return NULL;
    while (!g_game_quit && !hb_stop_requested()) {
        long m = now_ms(), w = wall_ms();
        int woke = hb_resume_gap(pm, m, pw, w, HB_WAKE_GAP_MS);
        int was_down = r.down;
        int a = hb_rest_step(&r, hb_rest_sys_going_down(), woke, g_stream_up, m);
        pm = m;
        pw = w;
        g_rest_down = r.down;
        if (a == HB_REST_STOP) {
            log_line("rest: console going to rest mode — stopping the stream");
            g_rest_stop = 1;
        } else if (!was_down && r.down) {
            log_line("rest: console going to rest mode, releasing Bluetooth controller");
        }
        if (a == HB_REST_RESUME || (was_down && !r.down)) {
            log_line("rest: awake again");
            g_rest_wake = 1;
        }
        usleep(250 * 1000);
    }
    return NULL;
}
static void usb_audio_refresh(int force);

/* USB watcher: a /dev listing every second (no device opened), the full
 * USB headphone scan only when that changes or every 15 s. */
static pthread_t g_usb_thr;
static int g_usb_thr_up;
static void *usb_thread(void *arg)
{
    unsigned sig = 0;
    long last = 0;
    int i;
    (void)arg;
    while (!g_game_quit && !hb_stop_requested()) {
        if (g_rest_down) {
            usleep(250 * 1000);
            continue;
        }
        unsigned s = hci_usb_node_sig();
        long now = now_ms();
        if (s != sig || now - last >= 15000) {
            sig = s;
            last = now;
            usb_audio_refresh(0);
        }
        for (i = 0; i < 4 && !g_game_quit; i++) usleep(250 * 1000);
    }
    return NULL;
}

static void *game_thread(void *arg)
{
    char last[16] = "";
    (void)arg;
    CTL_LOCK(&g_ctl);
    g_ctl.game_avail = hb_game_sys_avail();
    CTL_UNLOCK(&g_ctl);
    if (!g_ctl.game_avail) return NULL;
    while (!g_game_quit && !hb_stop_requested()) {
        char id[16], name[HB_GAME_NAME] = "";
        int i;
        hb_game_sys_running(id, (int)sizeof id);
        if (strcmp(id, last)) {
            if (id[0]) {
                int gi;
                hb_game_sys_name(id, name, (int)sizeof name);
                CTL_LOCK(&g_ctl);
                gi = hb_games_find(&g_games, id);
                if (!name[0] && gi >= 0) snprintf(name, sizeof name, "%s", g_games.g[gi].name);
                CTL_UNLOCK(&g_ctl);
            }
            log_line("game: %s%s%s", id[0] ? id : "none", name[0] ? " " : "", name);
            CTL_LOCK(&g_ctl);
            snprintf(g_ctl.game_id, sizeof g_ctl.game_id, "%s", id);
            snprintf(g_ctl.game_name, sizeof g_ctl.game_name, "%s", name);
            CTL_UNLOCK(&g_ctl);
            snprintf(last, sizeof last, "%s", id);
        }
        for (i = 0; i < 12 && !g_game_quit; i++) usleep(250 * 1000);
    }
    return NULL;
}

/* ---- restore ------------------------------------------------------ */

/* The page restored a backup: read the saved headsets, their settings, the
 * gain and the game profiles again. The headset in use keeps playing. */
static void reload_settings(headset_ini *ini)
{
    int reload;
    CTL_LOCK(&g_ctl);
    reload = g_ctl.req_reload;
    g_ctl.req_reload = 0;
    CTL_UNLOCK(&g_ctl);
    if (!reload) return;
    g_npaired = paired_load(PAIRED_INI, g_paired, PAIRED_MAX);
    log_line("blocklist: %d entries loaded from %s", hb_block_load(NULL), HB_BLOCK_PATH);
    if (!g_stream_up) {
        headset_ini fresh;
        memset(&fresh, 0, sizeof fresh);
        if (headset_ini_load(&fresh) || fresh.have_addr) *ini = fresh;
        if (!ini->ok && g_npaired) use_saved(0, ini);
    }
    CTL_LOCK(&g_ctl);
    games_load();
    games_publish_locked();
    g_game_applied[0] = 0;               /* re-applied on the next tick */
    if (g_prefs_have) {
        hb_prefs p;
        hb_prefs_default(&p);
        if (hb_prefs_load(HB_PREFS_DIR, g_prefs_addr, &p)) {
            g_prefs = p;
            prefs_to_ctl();
        }
    } else {
        g_ctl.gain_pct = read_gain_pct();
    }
    g_ctl.key_vol = read_key_vol();
    g_ctl.auto_connect = read_auto_connect();
    CTL_UNLOCK(&g_ctl);
    publish_saved(g_stream_up ? ini : (ini->ok ? ini : NULL));
    log_line("restore: settings reloaded (%d saved headset(s))", g_npaired);
}

/* Forward-declared above bg_tick; defined near the stream helpers. */
static void note_event(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* Apply a pending device rename from the web page without interrupting
 * streaming or scans. */
static void apply_rename(headset_ini *ini)
{
    unsigned char addr[6];
    char name[64], astr[18];
    int req, i;
    CTL_LOCK(&g_ctl);
    req = g_ctl.req_rename;
    if (req) {
        memcpy(addr, g_ctl.req_rename_addr, 6);
        snprintf(name, sizeof name, "%s", g_ctl.req_rename_name);
        g_ctl.req_rename = 0;
    }
    CTL_UNLOCK(&g_ctl);
    if (!req) return;
    if (!paired_rename(g_paired, g_npaired, addr, name)) {
        log_line("saved: rename ignored (unknown device or empty name)");
        return;
    }
    i = paired_find(g_paired, g_npaired, addr);
    if (!paired_save(PAIRED_INI, g_paired, g_npaired))
        log_line("saved: cannot write %s", PAIRED_INI);
    if (ini && ini->ok && !memcmp(ini->addr, addr, 6)) {
        snprintf(ini->name, sizeof ini->name, "%s", g_paired[i].name);
        if (!headset_ini_save(ini)) log_line("saved: cannot write headset.ini");
        CTL_LOCK(&g_ctl);
        snprintf(g_ctl.device, sizeof g_ctl.device, "%s", ini->name);
        if (g_stream_up)
            snprintf(g_ctl.detail, sizeof g_ctl.detail, "connected %s", ini->name);
        games_publish_locked();
        CTL_UNLOCK(&g_ctl);
    } else {
        CTL_LOCK(&g_ctl);
        games_publish_locked();
        CTL_UNLOCK(&g_ctl);
    }
    publish_saved(g_stream_up ? ini : (ini && ini->ok ? ini : NULL));
    paired_addr_text(addr, astr);
    log_line("saved: renamed %s to \"%s\"", astr, g_paired[i].name);
    note_event("Renamed to %s", g_paired[i].name);
}

/* Game profile and restore checks for the loops that wait (idle, scan
 * list, rejoin), at most once a second. */
static void bg_tick(headset_ini *ini)
{
    static long last;
    long now = now_ms();
    apply_rename(ini);
    if (now - last < 1000) return;
    last = now;
    persist_gain_if_dirty();
    reload_settings(ini);
    game_tick();
}

/* One line in the log and on the page (last few codec switches / drops). */
static void note_event(const char *fmt, ...)
{
    char buf[HB_EVENT_LEN];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    (void)hb_utf8_clean(buf);     /* a long name cut mid-character: no stray bytes */
    log_line("%s", buf);
    ctl_event(&g_ctl, buf);
}

/* Codec change on the open link: the hb_cswitch in-place steps (asked
 * codec, then plain SBC). 1 = streaming again; 0 = the link is gone or the
 * headset refused both, g_cs then holds the reconnect steps. */
static int codec_switch_in_place(avdtp_session *av, btlink *link, int want, int no_xq)
{
    hb_cs_begin(&g_cs, want, no_xq);
    while (g_cs.step == HB_CS_INPLACE || g_cs.step == HB_CS_INPLACE_SBC) {
        int w = g_cs.step == HB_CS_INPLACE ? g_cs.want : HB_CODEC_SBC;
        int ok = avdtp_switch_codec(av, w, g_cs.no_xq);
        int up = btlink_is_up(link) && btlink_chan_is_open(link, av->sig_scid);
        if (!ok) log_line("switch: in-place %s failed (link %s)", hb_codec_key(w), up ? "up" : "gone");
        hb_cs_next(&g_cs, ok, up);
    }
    if (g_cs.step == HB_CS_DONE) {
        log_line("switch: now %s, headset stayed connected", av->codec.name ? av->codec.name : "SBC");
        note_event("Sound quality changed");
        g_cs.step = HB_CS_IDLE;
        return 1;
    }
    return 0;
}


/* Encode + send up to max_sbc frames from pcm[frames]. Returns packets sent. */
/* Packs SBC frames into media packets of up to per_pkt frames. */
typedef struct {
    avdtp_session *av;
    sbc_encoder *enc;
    hb_ldac_enc *lenc;   /* LDAC encoder (enc is NULL then) */
    hb_ldac_abr labr;
    lhdc_enc *henc;      /* LHDC encoder (enc/lenc are NULL then) */
    hb_aac_enc *acenc;   /* AAC-LC encoder (enc/lenc/henc NULL then) */
    int lq, lq_min, lq_max;
    long l_last_drops;
    int l_stable_s, l_backoff_s, l_ceiling, l_ceiling_s, l_grace_s;
    int aac_lv[4];       /* AAC bit rate steps, low to high (lq indexes it) */
    btlink *link;
    hb_rate rate;
    int fsz, samples_per, per_pkt, mtu;
    int pkt_ms;          /* duration of one media packet (LDAC varies) */
    hb_tune tune;        /* tuned frames/packet ceiling (tune.max_pp, 0 = MTU fit) */
    int queue_ms;        /* media queue target (latency slider), ms */
    long bl_sum, bl_n;   /* backlog samples since the last status (latency estimate) */
    int rate_hz;
    unsigned char buf[HCI_PKT_MAX];
    int nbytes, nframes;
    long pkts, frames;
    long last_ok_ms;     /* last media packet the radio took (silence watchdog, #40) */
    int fails;           /* media sends failed in a row */
    int wd_rebinds;      /* watchdog SUSPEND+START tries since the last good packet */
} packer;

/* As many whole frames as the media MTU holds (RTP 12 + SBC header 1;
 * the NUM field is 4 bits, so at most 15), from the frame length at the
 * bitpool in use. */
/* Frames/packet without the tuner's ceiling: MTU fit, buffer, latency target. */
static int packer_fit(const packer *p)
{
    int pp = hb_frames_per_packet(p->mtu, p->fsz);       /* always MTU-capped */
    int lat_pp = hb_latency_frames_cap(p->queue_ms, p->rate_hz, p->samples_per);
    if (pp * p->fsz > (int)sizeof p->buf) pp = (int)sizeof p->buf / p->fsz;
    if (lat_pp > 0 && pp > lat_pp) pp = lat_pp;
    return pp < 1 ? 1 : pp;
}

static void packer_size(packer *p)
{
    if (p->acenc) {
        p->samples_per = hb_aac_enc_frame_samples(p->acenc);   /* 1024 */
        p->fsz = (hb_aac_enc_bitrate(p->acenc) * 1024 / 48000 + 7) / 8 + 12;
        if (p->fsz <= 0) p->fsz = 700;
        p->per_pkt = 1;                 /* one AudioMuxElement per packet */
        p->pkt_ms = p->samples_per * 1000 / (p->rate_hz > 0 ? p->rate_hz : 48000);
        if (p->pkt_ms < 1) p->pkt_ms = 1;
        if (p->link) btlink_set_media_pace(p->link, p->pkt_ms);
        return;
    }
    if (p->henc) {
        int block = lhdc_enc_block(p->henc);
        p->samples_per = block > 0 ? block : 240;
        p->fsz = (lhdc_enc_kbps(p->henc) * 5 + 7) / 8;
        if (p->fsz <= 0) p->fsz = 563;
        p->per_pkt = (p->mtu - LHDC_PACKET_OVERHEAD) / p->fsz;
        if (p->per_pkt < 1) p->per_pkt = 1;
        p->pkt_ms = p->per_pkt * p->samples_per * 1000 /
                    (p->rate_hz > 0 ? p->rate_hz : 48000);
        if (p->pkt_ms < 1) p->pkt_ms = 1;
        if (p->link) btlink_set_media_pace(p->link, p->pkt_ms);
        return;
    }
    if (p->lenc) {
        /* The LDAC encoder decides the packet size (2/3/6 frames by
         * quality step). Keep the last real size; 2 frames until the
         * first packet. */
        p->fsz = 330;
        if (p->per_pkt < 1) p->per_pkt = 2;
        p->pkt_ms = p->per_pkt * 128 * 1000 / (p->rate_hz > 0 ? p->rate_hz : 48000);
        if (p->link)
            btlink_set_media_pace(p->link, p->pkt_ms);
        return;
    }
    p->fsz = (int)sbc_encoder_frame_bytes(p->enc);
    if (p->fsz <= 0) p->fsz = 29;
    p->per_pkt = packer_fit(p);
    if (p->tune.max_pp > 0 && p->per_pkt > p->tune.max_pp) p->per_pkt = p->tune.max_pp;
    if (p->link && p->rate_hz > 0)
        btlink_set_media_pace(p->link, (long)p->per_pkt * p->samples_per * 1000L / p->rate_hz);
}

static void packer_flush(packer *p)
{
    int bp;
    if (p->lenc || p->henc || p->acenc) return; /* LDAC/LHDC/AAC send complete packets in packer_feed */
    if (p->nframes <= 0) return;
    if (avdtp_send_media(p->av, p->buf, p->nbytes, p->samples_per * p->nframes,
                         p->nframes)) {
        p->pkts++;
        p->frames += p->nframes;
        p->last_ok_ms = now_ms();
        p->fails = 0;
        p->wd_rebinds = 0;
    } else {
        p->fails++;
    }
    p->nbytes = p->nframes = 0;
    p->bl_sum += btlink_tx_backlog(p->link);
    p->bl_n++;
    /* Between packets: adapt the bitpool to what the radio delivers. */
    bp = hb_rate_update(&p->rate, now_ms(), btlink_tx_backlog(p->link),
                        btlink_media_cap(p->link), btlink_tx_dropped(p->link));
    if (bp != sbc_encoder_bitpool(p->enc)) {
        int old = sbc_encoder_bitpool(p->enc), old_pp = p->per_pkt;
        sbc_encoder_set_bitpool(p->enc, bp);
        packer_size(p);
        log_line("media: bitpool %d -> %d (queue %d, dropped %ld): %d-byte frames, %d -> %d frames/packet",
                 old, bp, btlink_tx_backlog(p->link), btlink_tx_dropped(p->link),
                 p->fsz, old_pp, p->per_pkt);
    }
}

/* Once a second: measure what this link really delivers (credits returned
 * and packets sent per second, drops) and tune the media queue depth,
 * frames per packet and the bitpool ceiling from it. Same logic for every
 * headset or speaker. */
static void tune_link(packer *p, long now)
{
    static unsigned long l_sent, l_cred;
    static long l_drop, l_t;
    unsigned long sent = 0, cred = 0;
    long drops = btlink_tx_dropped(p->link), dt;
    int limit = 0, pkt_ms, cap, act;
    double need_pps, cred_pps;
    hb_tune_in in;

    btlink_tx_counters(p->link, &sent, &cred, &limit);
    if (!l_t || sent < l_sent) {                  /* new link */
        l_sent = sent; l_cred = cred; l_drop = drops; l_t = now;
        hb_tune_init(&p->tune);
        return;
    }
    dt = now - l_t;
    if (dt < 900) return;
    if (p->lenc || p->henc || p->acenc) {
        /* LDAC/LHDC/AAC packet size is the encoder's; only the
         * queue depth is tuned here. The step controller runs per packet. */
        pkt_ms = p->pkt_ms > 0 ? p->pkt_ms : 5;
        cap = hb_media_queue_cap(pkt_ms, p->queue_ms);
        if (cap != btlink_media_cap(p->link)) {
            btlink_set_media_cap(p->link, cap);
            log_line("tune: media queue %d packets (~%d ms at %d ms/packet)",
                     btlink_media_cap(p->link), btlink_media_cap(p->link) * pkt_ms, pkt_ms);
        }
        l_sent = sent; l_cred = cred; l_drop = drops; l_t = now;
        return;
    }
    pkt_ms = p->rate_hz > 0 ? p->per_pkt * p->samples_per * 1000 / p->rate_hz : 25;
    if (pkt_ms < 1) pkt_ms = 1;
    need_pps = 1000.0 / pkt_ms;
    cred_pps = (double)(cred - l_cred) * 1000.0 / (double)dt;

    /* Queue: about queue_ms of audio (low latency ~200 ms, stable ~1 s),
     * whatever the packet size. */
    cap = hb_media_queue_cap(pkt_ms, p->queue_ms);
    if (cap != btlink_media_cap(p->link)) {
        btlink_set_media_cap(p->link, cap);
        log_line("tune: media queue %d packets (~%d ms at %d ms/packet)", btlink_media_cap(p->link),
                 btlink_media_cap(p->link) * pkt_ms, pkt_ms);
    }

    /* Frames per packet from the credits this link returns (linktune.h). */
    memset(&in, 0, sizeof in);
    in.now = now;
    in.per_pkt = p->per_pkt;
    in.fit_pp = packer_fit(p);
    in.cred_pps = cred_pps;
    in.need_pps = need_pps;
    in.new_drops = drops > l_drop ? (int)(drops - l_drop) : 0;
    in.backlog = btlink_tx_backlog(p->link);
    in.cap = btlink_media_cap(p->link);
    act = hb_tune_step(&p->tune, &in);
    if (act == HB_TUNE_DIP) {
        int old = sbc_encoder_bitpool(p->enc);
        hb_rate_hold_floor(&p->rate, now, p->tune.freeze_until);
        if (p->rate.cur != old) {
            sbc_encoder_set_bitpool(p->enc, p->rate.cur);
            packer_size(p);
        }
        log_line("tune: %s for %d s (%ld dropped, backlog %d/%d, %.0f credits/s for %.0f packets/s, bitpool %d -> %d)",
                 hb_tune_name(act), HB_TUNE_FREEZE_MS / 1000, drops - l_drop, in.backlog, in.cap,
                 cred_pps, need_pps, old, p->rate.cur);
    } else if (act != HB_TUNE_KEEP) {
        int old_pp = p->per_pkt;
        packer_size(p);
        log_line("tune: %s, %.0f credits/s for %.0f packets/s, %ld dropped, backlog %d: %d -> %d frames/packet (fit %d)",
                 hb_tune_name(act), cred_pps, need_pps, drops - l_drop, in.backlog, old_pp, p->per_pkt, in.fit_pp);
    }
    /* Bitpool: only step up while the link returns credits with headroom. */
    /* (Paced packets waiting for their due time are not a backlog.) */
    if (cred_pps < need_pps * 1.15 && btlink_tx_backlog(p->link) > HB_RATE_SLACK)
        hb_rate_not_calm(&p->rate, now);
    l_sent = sent; l_cred = cred; l_drop = drops; l_t = now;
}

/* Encode pcm[frames] and send full packets. Returns 0 on encode error. */
static int packer_feed(packer *p, const int16_t *pcm, int frames)
{
    int off = 0;

    if (p->acenc) {
        while (off < frames) {
            int used = 0, len = 0, r;
            r = hb_aac_enc_encode(p->acenc, pcm + off * 2, frames - off, &used,
                                  p->buf, (int)sizeof p->buf, &len);
            off += used;
            if (r < 0) {
                log_line("media: AAC encode error");
                return 0;
            }
            if (r > 0) {
                if (avdtp_send_media(p->av, p->buf, len, p->samples_per, 1)) {
                    p->pkts++;
                    p->frames++;
                    p->last_ok_ms = now_ms();
                    p->fails = 0;
                    p->wd_rebinds = 0;
                } else {
                    p->fails++;
                }
                p->bl_sum += btlink_tx_backlog(p->link);
                p->bl_n++;
            }
            if (used == 0) break;
        }
        return 1;
    }

    if (p->henc) {
        while (off < frames) {
            int used = 0, len = 0, nf = 0, r;
            r = lhdc_enc_feed(p->henc, pcm + off * 2, frames - off, &used,
                              p->buf, (int)sizeof p->buf, &len, &nf);
            off += used;
            if (r < 0) {
                log_line("media: LHDC encode error");
                return 0;
            }
            if (r > 0) {
                if (avdtp_send_media(p->av, p->buf, len,
                                     p->samples_per * nf, nf)) {
                    p->pkts++;
                    p->frames += nf;
                    p->last_ok_ms = now_ms();
                    p->fails = 0;
                    p->wd_rebinds = 0;
                } else {
                    p->fails++;
                }
                p->per_pkt = nf;
                p->pkt_ms = nf * p->samples_per * 1000 /
                            (p->rate_hz > 0 ? p->rate_hz : 48000);
                if (p->pkt_ms < 1) p->pkt_ms = 1;
                btlink_set_media_pace(p->link, p->pkt_ms);
                {
                    int cap = hb_media_queue_cap(p->pkt_ms, p->queue_ms);
                    if (cap != btlink_media_cap(p->link))
                        btlink_set_media_cap(p->link, cap);
                }
                p->bl_sum += btlink_tx_backlog(p->link);
                p->bl_n++;
            }
            if (used == 0) break;
        }
        return 1;
    }

    if (p->lenc) {
        while (off < frames) {
            int used = 0, fn = 0, n, step;
            n = hb_ldac_encode(p->lenc, pcm + off * 2, frames - off, &used,
                               p->buf, sizeof p->buf, &fn);
            off += used;
            if (n < 0) {
                log_line("media: LDAC encode error");
                return 0;
            }
            if (n > 0) {
                if (avdtp_send_media(p->av, p->buf, n, 128 * fn, fn)) {
                    p->pkts++;
                    p->frames += fn;
                    p->last_ok_ms = now_ms();
                    p->fails = 0;
                    p->wd_rebinds = 0;
                } else {
                    p->fails++;
                }
                p->per_pkt = fn;
                p->pkt_ms = 128 * fn * 1000 / (p->rate_hz > 0 ? p->rate_hz : 48000);
                if (p->pkt_ms < 1) p->pkt_ms = 1;
                btlink_set_media_pace(p->link, p->pkt_ms);
                {
                    int cap = hb_media_queue_cap(p->pkt_ms, p->queue_ms);
                    if (cap != btlink_media_cap(p->link))
                        btlink_set_media_cap(p->link, cap);
                }
                p->bl_sum += btlink_tx_backlog(p->link);
                p->bl_n++;
                step = hb_ldac_abr_update(&p->labr, now_ms(),
                                          btlink_tx_backlog(p->link),
                                          btlink_media_cap(p->link),
                                          btlink_tx_dropped(p->link));
                {
                    int old = hb_ldac_current_step(p->lenc);
                    if (step != old && hb_ldac_set_step(p->lenc, step) == 0)
                        log_line("media: LDAC step %d -> %d (%d kbps, queue %d, dropped %ld)",
                                 old, step, hb_ldac_kbps_now(p->lenc),
                                 btlink_tx_backlog(p->link),
                                 btlink_tx_dropped(p->link));
                }
            }
            if (used == 0) break;
        }
        return 1;
    }

    while (off < frames) {
        int chunk = frames - off, got;
        if (chunk > p->samples_per) chunk = p->samples_per;
        got = sbc_encoder_encode(p->enc, pcm + off * 2, chunk, p->buf + p->nbytes,
                                 sizeof p->buf - (size_t)p->nbytes);
        off += chunk;
        if (got < 0) {
            log_line("media: SBC encode error");
            return 0;
        }
        if (got == 0) continue;
        if (p->nframes && HB_MEDIA_HDR + p->nbytes + got > p->mtu) {
            /* Never exceed the MTU, whatever the frame count says: the new
             * frame starts the next packet. */
            unsigned char keep[HCI_PKT_MAX];
            memcpy(keep, p->buf + p->nbytes, (size_t)got);
            packer_flush(p);
            memcpy(p->buf, keep, (size_t)got);
        }
        p->nbytes += got;
        p->nframes += got / p->fsz > 0 ? got / p->fsz : 1;
        if (p->nframes >= p->per_pkt ||
            p->nbytes + p->fsz > (int)sizeof p->buf)
            packer_flush(p);
    }
    return 1;
}

enum { RUN_DROPPED = 0, RUN_STOP = 1, RUN_FAIL = 2, RUN_PAUSED = 3, RUN_SWITCH = 4, RUN_AWAY = 5,
       RUN_FORGOT = 6, RUN_SWITCH_IN = 7, RUN_AUTO_IDLE = 8 };

/* One connection: select/connect → AVDTP → SBC → capture → stream until
 * the stop file or a link drop. */
static int run_session(a2dp_session *asess, hci_t hci, headset_ini *ini)
{
    btlink *link = NULL;
    avdtp_session av;
    sbc_encoder *enc = NULL;
    hb_ldac_enc *lenc = NULL;
    lhdc_enc *henc = NULL;
    hb_aac_enc *acenc = NULL;
    avcap2_session *cap = NULL;
    sbc_config scfg;
    packer pk;
    int aac_lv[4], aac_nlv = 0;
    unsigned av_psm = 0, mtu;
    int16_t pcm[PCM_CAP_FRAMES * 2];
    int rc = RUN_FAIL, r = 0;
    long t_start, t_stat, samples = 0, reads_ok = 0, reads_empty = 0;
    double tone_phase = 0.0, sine_phase = 0.0;
    float peak_seen = 0.f;
    int tone = 0, tone_file = 0, gain_milli = 1000, out_peak = 0, gain_pct, muted;
    hb_night night;
    hb_batt_alert balert;
    int rest_now = 0;
    int hs_vol = -1, avst = 0, want_codec = HB_CODEC_AUTO, xq_bad_s = 0, xq_low_s = 0, settle_s = 0;
    static hb_eq eq;
    unsigned eq_seq = 0;
    long xq_drops = 0;
    int lat_changed = 0;
    hb_latency lat;
    int cs_want = -1, cs_no_xq = 0, switched = 0;
    /* Codecs refused on this connection, the one Auto -> AAC move and the
     * one late scan (a2dp/codecpol.c, host-tested). */
    hb_codecpol cpol = { 0, -1, 0, 0 };   /* same as hb_codecpol_init() */
    int ldac_q_live = g_prefs.ldac_q;   /* preset in effect */
    int vol_applied = 0, vol_auto = 0;   /* headset volume sent once on connect */
    unsigned char forget_addr[6];        /* RUN_FORGOT: delete after the clean disconnect */
    unsigned char switch_from[6];        /* RUN_SWITCH_IN: the headset we leave */
    hb_linkq lq;                         /* drops per minute for the link meter */
    hb_lat_backoff bo;                   /* low buffer target: step back on drops */
    hb_lat_auto la;                      /* adaptive latency (Auto): lowest drop-free buffer */
    int la_on = 0;
    long la_drops = 0;
    int la_full_s = 0;                   /* seconds the queue sat full while dropping */
    int fl_s = 0, fl_stage = 0, fl_restarts = 0;   /* flood self-recovery (any latency mode) */
    int hs_dirty = 0, lat_n = 0;
    long lat_sum = 0;

    memset(&av, 0, sizeof av);
    {
        /* Manual only: act on what the user pressed, one attempt, no
         * background paging. Nothing pressed (start-up, after a drop):
         * stay idle, or show the scan list when nothing is saved yet. */
        hb_cmd pend = g_pending;
        int user = g_user_connect;
        memset(&g_pending, 0, sizeof g_pending);
        if (g_ready) {
            link = g_ready;
            av_psm = g_ready_psm;
            g_ready = NULL;
            r = 1;
        } else if (pend.kind == CMD_ADDR || pend.kind == CMD_INDEX) {
            r = try_pick(asess, hci, &pend, NULL, NULL, 0, ini, &link, &av_psm);
        } else if (pend.kind == CMD_RECONNECT || (user && pend.kind == CMD_NONE)) {
            int cs = pend.kind == CMD_RECONNECT && g_cs.step == HB_CS_RECONNECT;
            if (ini->ok) {
                hold_clear(ini->addr);
                /* Listen first. A page right after we dropped the link is
                 * ignored for minutes (Xbox); the headset connects in when
                 * it is ready. */
                if (cs) {
                    int left = g_cs.delay_ms > 0 ? (int)g_cs.delay_ms : 8000;
                    while (left > 0 && r != 1 && !hb_stop_requested() && !cmd_waiting()) {
                        int slice = left > 5000 ? 5000 : left;
                        r = listen_saved(hci, ini, &link, &av_psm, slice);
                        left -= slice;
                    }
                }
                if (r != 1)
                    r = try_saved(hci, ini, &link, &av_psm, HB_PAGE_MS);
                while (cs && r != 1 && !hb_stop_requested() && !cmd_waiting() &&
                       hb_cs_next(&g_cs, 0, 0) == HB_CS_RECONNECT) {
                    int left = g_cs.delay_ms > 0 ? (int)g_cs.delay_ms : 8000;
                    log_line("switch: listen, then gentle page %d of %d", g_cs.attempt, HB_CS_TRIES);
                    write_status("disconnected waiting for %s", ini->name[0] ? ini->name : "-");
                    while (left > 0 && !hb_stop_requested() && !cmd_waiting()) {
                        int slice = left > 5000 ? 5000 : left;
                        if (listen_saved(hci, ini, &link, &av_psm, slice)) { r = 1; break; }
                        left -= slice;
                    }
                    if (r == 1) break;
                    hold_clear(ini->addr);
                    r = try_saved(hci, ini, &link, &av_psm, HB_PAGE_MS);
                }
                if (cs) note_event("%s", r == 1 ? "Headset reconnected" : "Could not reconnect. Press Connect");
                if (r != 1)
                    write_status("error %s %s", conn_fail_label(0), ini->name[0] ? ini->name : "-");
            } else if (g_npaired) {
                headset_ini first = g_paired[0];        /* most recent saved device */
                first.ok = first.have_addr = 1;
                hold_clear(first.addr);
                r = try_saved(hci, &first, &link, &av_psm, HB_PAGE_MS);
                if (r == 1) {
                    *ini = first;
                    keep_identity(ini);
            if (!headset_ini_save(ini)) log_line("saved: cannot write headset.ini");
                    publish_saved(ini);
                } else {
                    write_status("error %s %s", conn_fail_label(0), first.name[0] ? first.name : "-");
                }
            }
        } else if (pend.kind == CMD_AUTO_RECONNECT) {
            /* Startup auto-reconnect (USB adapter only): actively page the
             * last-used headset once without surfacing an error if it is off. */
            if (ini->ok && !hb_block_has(ini->addr)) {
                int req_conn;
                hold_clear(ini->addr);
                g_user_connect = 0;
                g_bg_page = 1;
                r = try_saved(hci, ini, &link, &av_psm, HB_PAGE_MS);
                g_bg_page = 0;
                if (r == 1) {
                    note_event("Auto-reconnected to %s", ini->name[0] ? ini->name : "the headset");
                } else {
                    set_why("");
                    write_status("disconnected");
                    ctl_set_state("disconnected", NULL);
                    CTL_LOCK(&g_ctl);
                    req_conn = g_ctl.req_connect;
                    CTL_UNLOCK(&g_ctl);
                    if (!hb_stop_requested() && !cmd_waiting() && !req_conn && !transport_dead(hci)) {
                        rc = RUN_AUTO_IDLE;
                        goto done;
                    }
                }
            }
        }
        g_user_connect = 0;
        g_cs.step = HB_CS_IDLE;
        if (hb_stop_requested()) { rc = RUN_STOP; goto done; }
        if (r != 1) {
            /* Not connected: keep the device list fresh (inquiry only, no
             * paging) and wait for the user's choice. A failed attempt
             * keeps its error label. */
            {
                int sel = discover_and_select(asess, hci, ini, &link, &av_psm, pend.kind == CMD_SCAN);
                if (!sel) {
                    log_line("select: no A2DP sink found / paired");
                    goto done;
                }
            }
        }
    }
    log_line("stream: encrypted ACL ready, AVDTP PSM %#x", av_psm);
    set_target(ini->addr);                 /* others calling now: busy */

    prefs_attach(ini->addr);
    ldac_q_live = g_prefs.ldac_q;
    g_game_applied[0] = 0;                 /* a running game's profile over the headset's */
    game_tick();
    CTL_LOCK(&g_ctl);
    want_codec = g_ctl.codec_pref;
    CTL_UNLOCK(&g_ctl);
    {
        int av_ok;
        av.held_codec = g_prefs.held_codec;
        av.held_bp = g_prefs.held_bp;
        av_ok = avdtp_setup(&av, link, av_psm, want_codec, g_prefs.auto_no_xq);
        if (!av_ok && av.unsupported_format) {
            /* Retrying cannot help: the sink cannot take 48 kHz stereo. */
            g_kept_link = 0;
            log_line("stream: %s takes no 48 kHz stereo SBC; HearBridge has no resampler or "
                     "downmix, so it does not stream to it", ini->name[0] ? ini->name : "the headset");
            write_status("error unsupported-format %s", ini->name[0] ? ini->name : "-");
            notify("HearBridge: %s is not supported (needs 48 kHz stereo)",
                   ini->name[0] ? ini->name : "this device");
            goto done;
        }
        if (!av_ok && g_kept_link && !hb_stop_requested()) {
            /* Kept pairing link: AVDTP failed there — close, page, retry once. */
            log_line("stream: AVDTP on the pairing link failed — closing it and paging");
            btlink_disconnect(link);
            btlink_destroy(link);
            link = NULL;
            memset(&av, 0, sizeof av);
            av.held_codec = g_prefs.held_codec;
            av.held_bp = g_prefs.held_bp;
            {
                long w = now_ms() + 1000;
                while (now_ms() < w) idle_pump(hci, 50);
            }
            g_user_connect = 1;
            g_av_fail_ms = now_ms();
            av_ok = connect_and_probe(hci, ini, &link, &av_psm, HB_PAGE_MS) == 1 &&
                    avdtp_setup(&av, link, av_psm, want_codec, g_prefs.auto_no_xq);
            g_user_connect = 0;
        }
        g_kept_link = 0;
        if (!av_ok) {
            g_av_fail_ms = now_ms();
            log_line("stream: AVDTP setup failed");
            write_status("error avdtp");
            goto done;
        }
    }

stream_setup:
    /* The headset did not end up on what was asked: stream what we have
     * now (plain SBC). The user's saved codec choice stays untouched; the
     * loop switches to it once it shows up in codec_avail. */
    if (want_codec != HB_CODEC_AUTO && av.codec.codec != want_codec)
        log_line("codec: %s not active (using %s for now)", hb_codec_key(want_codec),
                 hb_codec_key(av.codec.codec));
    want_codec = hb_codecpol_after_setup(&cpol, want_codec, av.codec.codec,
                                         av.codec.avail, switched);
    memset(&scfg, 0, sizeof scfg);
    scfg.sample_rate = av.sink.sample_rate ? av.sink.sample_rate : 48000;
    scfg.channels = av.sink.channels ? av.sink.channels : 2;
    if (scfg.sample_rate != 48000 || scfg.channels != 2) {
        /* avdtp only configures 48 kHz stereo; never stream anything else. */
        log_line("stream: sink format %d Hz / %d ch is not 48 kHz stereo — not streaming",
                 scfg.sample_rate, scfg.channels);
        write_status("error unsupported-format %s", ini->name[0] ? ini->name : "-");
        goto done;
    }

    mtu = btlink_chan_peer_mtu(link, av.media_scid);
    if (!mtu) mtu = 672;
    /* #40: packets are sized to the headset's MTU, but each must also fit
     * one ACL packet of this controller, or it has to be fragmented. */
    if ((int)mtu > btlink_acl_payload_max(link)) {
        log_line("stream: media MTU %u capped to %d (controller ACL size)", mtu,
                 btlink_acl_payload_max(link));
        mtu = (unsigned)btlink_acl_payload_max(link);
    }

    if (av.codec.codec == HB_CODEC_LHDC) {
        henc = lhdc_enc_open(&av.codec.lhdc, (int)mtu - LHDC_PACKET_OVERHEAD);
        if (!henc) {
            log_line("stream: LHDC encoder open failed (media MTU %u)", mtu);
            goto done;
        }
        log_line("stream: LHDC encoder open, %d-bit, %d kbps, media MTU %u",
                 av.codec.lhdc.bits, lhdc_enc_kbps(henc), mtu);
    } else if (av.codec.codec == HB_CODEC_LDAC) {
        /* Mirror the vendor ABR: start at the preset's floor and climb. */
        int step = hb_ldac_abr_floor_step(g_prefs.ldac_q);
        if (mtu < 679) {
            log_line("stream: LDAC needs media MTU 679, the sink has %u", mtu);
            write_status("error unsupported-format %s", ini->name[0] ? ini->name : "-");
            goto done;
        }
        lenc = hb_ldac_open((int)mtu, step, 48000);
        if (!lenc) {
            log_line("stream: LDAC encoder open failed (MTU %u, step %d)", mtu, step);
            goto done;
        }
        log_line("stream: LDAC encoder open, preset %s, starting at %d kbps, "
                 "media MTU %u", g_prefs.ldac_q == 0 ? "HQ" :
                 g_prefs.ldac_q == 1 ? "SQ" : "MQ",
                 hb_ldac_kbps_now(lenc), mtu);
    } else if (av.codec.codec == HB_CODEC_AAC) {
        /* One AudioMuxElement per media packet: RTP 12 + LATM header and
         * PayloadLengthInfo (<= 10 B) + the AAC frame. The encoder caps every
         * frame at max_au (its bit reservoir cannot exceed it), so nothing is
         * ever larger than the MTU; the average runs at 95% of that cap
         * (672 MTU -> 650 B frames, ~231 kbps). 1024 samples = 21.33 ms. */
        int max_au = (int)mtu - 12 - 10;
        int cap_br, br = (int)av.codec.aac.bitrate;
        int floor_br = 96000;
        static const int aac_steps[3] = { 128000, 160000, 192000 };
        int si;
        if (max_au < 64) max_au = 64;
        cap_br = (int)((long)max_au * 8 * 48000L / 1024 * 95 / 100);
        /* never below 96 kbps, unless the sink's own ceiling is lower */
        if (av.sink.aac.max_bitrate && (int)av.sink.aac.max_bitrate < floor_br)
            floor_br = (int)av.sink.aac.max_bitrate;
        if (floor_br > cap_br) floor_br = cap_br;
        if (br > cap_br) br = cap_br;
        if (br < floor_br) br = floor_br;
        acenc = hb_aac_enc_open(48000, 2, br, 1, max_au);
        if (!acenc) {
            log_line("stream: AAC encoder open failed (media MTU %u, %d kbps)", mtu, br / 1000);
            goto done;
        }
        av.codec.aac.bitrate = (uint32_t)br;
        /* Bit rate steps for the backoff loop: 128/160/192 kbps where they
         * sit between the floor and the start rate, then the start rate. */
        aac_nlv = 0;
        for (si = 0; si < 3; si++)
            if (aac_steps[si] >= floor_br && aac_steps[si] < br)
                aac_lv[aac_nlv++] = aac_steps[si];
        aac_lv[aac_nlv++] = br;
        log_line("stream: AAC-LC encoder open, %d kbps (MTU cap %d kbps, frames <= %d B), media MTU %u",
                 hb_aac_enc_bitrate(acenc) / 1000, cap_br / 1000, max_au, mtu);
    } else {
        scfg.bitpool = av.bitpool;
        scfg.blocks = 16;
        scfg.subbands = 8;
        scfg.allocation = 0;
        scfg.joint_stereo = av.sink.joint_stereo;
        memcpy(scfg.a2dp_ie, av.sbc_cfg, 4);
        scfg.have_a2dp_ie = 1;
        enc = sbc_encoder_open(&scfg);
        if (!enc) {
            log_line("stream: SBC encoder open failed");
            goto done;
        }
    }

    if (!cap) cap = avcap2_session_open();
    if (!cap) {
        log_line("stream: Avcap2 open failed");
        goto done;
    }

    memset(&pk, 0, sizeof pk);
    hb_tune_init(&pk.tune);
    pk.av = &av;
    pk.enc = enc;
    pk.lenc = lenc;
    pk.henc = henc;
    pk.acenc = acenc;
    pk.link = link;
    pk.last_ok_ms = now_ms();
    pk.samples_per = acenc ? hb_aac_enc_frame_samples(acenc) : henc ? lhdc_enc_block(henc) : lenc ? 128 : sbc_encoder_frame_samples(enc);
    if (pk.samples_per <= 0) pk.samples_per = 128;
    pk.mtu = (int)mtu;
    pk.rate_hz = scfg.sample_rate;
    if (lenc) hb_ldac_abr_init(&pk.labr, g_prefs.ldac_q, now_ms());
    if (henc) {
        pk.lq = lhdc_enc_quality(henc);
        pk.lq_min = lhdc_enc_quality_min(henc);
        pk.lq_max = lhdc_enc_quality_max(henc);
        pk.l_last_drops = btlink_tx_dropped(link);
        pk.l_stable_s = 0;
        pk.l_backoff_s = 10;
        pk.l_ceiling = pk.lq_max;
        pk.l_ceiling_s = 0;
        pk.l_grace_s = 0;
    }
    if (acenc && aac_nlv > 0) {
        memcpy(pk.aac_lv, aac_lv, sizeof pk.aac_lv);
        pk.lq_min = 0;
        pk.lq_max = pk.lq = aac_nlv - 1;
        pk.l_last_drops = btlink_tx_dropped(link);
        pk.l_stable_s = 0;
        pk.l_backoff_s = 10;
        pk.l_ceiling = pk.lq_max;
        pk.l_ceiling_s = 0;
        pk.l_grace_s = 0;
    }
    hb_linkq_init(&lq);
    hb_lat_backoff_init(&bo);
    hb_lat_auto_init(&la, g_prefs_have ? g_prefs.lat_learned : 0);
    la_drops = btlink_tx_dropped(link);
    CTL_LOCK(&g_ctl);
    la_on = g_ctl.latency_auto;
    pk.queue_ms = la_on ? la.cur_ms : hb_latency_clamp(g_ctl.latency_ms);
    if (lenc && pk.queue_ms < HB_LDAC_MIN_QUEUE_MS) {
        log_line("latency: LDAC uses at least %d ms (asked %d)", HB_LDAC_MIN_QUEUE_MS,
                 pk.queue_ms);
        pk.queue_ms = HB_LDAC_MIN_QUEUE_MS;
    }
    if (acenc && pk.queue_ms < HB_AAC_MIN_QUEUE_MS) {
        log_line("latency: AAC uses at least %d ms (asked %d)", HB_AAC_MIN_QUEUE_MS,
                 pk.queue_ms);
        pk.queue_ms = HB_AAC_MIN_QUEUE_MS;
    }
    g_ctl.lat_auto_ms = la_on ? pk.queue_ms : 0;
    g_ctl.lat_backoff_ms = 0;
    CTL_UNLOCK(&g_ctl);
    if (la_on)
        log_line("latency: auto, starting at %d ms (%s)", la.cur_ms,
                 g_prefs_have && g_prefs.lat_learned ? "learned for this headset" : "default");
    packer_size(&pk);
    {
        /* Media queue from the first packet (tune_link() keeps it in step). */
        int pkt_ms = (pk.lenc || pk.henc || pk.acenc) ? pk.pkt_ms
                             : pk.per_pkt * pk.samples_per * 1000 / pk.rate_hz;
        if (pkt_ms < 1) pkt_ms = 1;
        btlink_set_media_cap(link, hb_media_queue_cap(pkt_ms, pk.queue_ms));
        log_line("stream: latency target %d ms, media queue %d packets (~%d ms)",
                 pk.queue_ms, btlink_media_cap(link), btlink_media_cap(link) * pkt_ms);
    }
    if (henc) {
        log_line("stream: media MTU %u, LHDC %d-bit, %d kbps (adapts %d-%d), %d samples/frame",
                 mtu, av.codec.lhdc.bits, lhdc_enc_kbps(henc),
                 pk.lq_min, pk.lq_max, pk.samples_per);
    } else if (lenc) {
        log_line("stream: media MTU %u, LDAC %d kbps, step %d, %d frames/packet",
                 mtu, hb_ldac_kbps_now(lenc), hb_ldac_current_step(lenc), pk.per_pkt);
    } else if (acenc) {
        log_line("stream: media MTU %u, AAC-LC %d kbps, %d samples/frame (one frame/packet)",
                 mtu, hb_aac_enc_bitrate(acenc) / 1000, pk.samples_per);
    } else {
        hb_rate_init(&pk.rate, av.bitpool_lo ? av.bitpool_lo : av.bitpool,
                     av.bitpool_hi ? av.bitpool_hi : av.bitpool,
                     sbc_encoder_bitpool(enc), now_ms());
        /* SBC HQ may climb above 53 (to the sink's maximum); SBC-XQ (dual
         * channel) stops at its own ceiling. */
        hb_rate_set_ceiling(&pk.rate, av.bitpool_hi ? av.bitpool_hi : av.bitpool,
                            av.codec.ceil);
        log_line("stream: media MTU %u, SBC frame %d bytes, %d frames/packet, bitpool %d "
                 "(adapts %d-%d)", mtu, pk.fsz, pk.per_pkt, sbc_encoder_bitpool(enc),
                 pk.rate.lo, pk.rate.hi);
    }

    /* Debug only: create /data/hearbridge/media_dump to write the first
     * media payloads to media_dump.bin (checked with tests/decode_dump). */
    if (file_exists(DUMP_FLAG_PATH)) {
        if (avdtp_dump_open(&av, DUMP_PATH, DUMP_PKTS))
            log_line("stream: dumping first %d media payloads to %s", DUMP_PKTS, DUMP_PATH);
        else
            log_line("stream: media dump %s not writable", DUMP_PATH);
    }
    tone_file = file_exists(TONE_PATH);

    /* AVRCP: most headsets open the control channel themselves right after
     * the stream starts; if not within ~1.5 s, open it ourselves. */
    {
        long w = now_ms() + 1500;
        while (now_ms() < w && !(btlink_avrcp_state(link) & 1))
            if (btlink_pump(link, 20) < 0) break;
        if (!(btlink_avrcp_state(link) & 1)) {
            log_line("avrcp: headset did not open AVRCP — opening it");
            if (!btlink_avrcp_connect(link))
                log_line("avrcp: control channel open failed (software gain only)");
        }
    }

    hb_eq_init(&eq);
    hb_night_init(&night, scfg.sample_rate);
    hb_batt_alert_reset(&balert);
    CTL_LOCK(&g_ctl);
    hb_night_set(&night, g_ctl.night);
    eq_seq = g_ctl.eq_seq;
    hb_eq_set(&eq, g_ctl.eq_on, g_ctl.eq_db, scfg.sample_rate);
    gain_pct = g_ctl.gain_pct;
    muted = g_ctl.muted;
    tone = g_ctl.tone || tone_file;
    g_ctl.sample_rate = scfg.sample_rate;
    g_ctl.audio_src = avcap2_session_usb(cap) ? 1 : 2;
    g_ctl.bitpool = (lenc || henc || acenc) ? 0 : av.bitpool;
    g_ctl.kbps = acenc ? hb_aac_enc_bitrate(acenc) / 1000 : henc ? lhdc_enc_kbps(henc) : lenc ? hb_ldac_kbps_now(lenc) : (int)((unsigned long)pk.fsz * (unsigned long)scfg.sample_rate / 16000UL);
    snprintf(g_ctl.codec, sizeof g_ctl.codec, "%s", av.codec.name ? av.codec.name : "SBC");
    g_ctl.codec_avail = av.codec.avail;
    CTL_UNLOCK(&g_ctl);
    log_line("stream: base gain %d%%%s%s", gain_pct, muted ? ", muted" : "",
             tone ? ", TEST TONE 1 kHz -6 dB" : "");

    write_status("connected %s", ini->name[0] ? ini->name : "-");
    ctl_set_state("streaming", ini->name);
    if (!switched) notify("hearbridge: connected %s", ini->name[0] ? ini->name : "headphones");
    else notify("HearBridge: now %s", av.codec.name ? av.codec.name : "SBC");
    gain_limiter_reset();
    log_line("stream: streaming until stop file or link drop");
    log_line("stream: playing on %s, %s %d kHz", ini->name[0] ? ini->name : "headset",
             av.codec.name ? av.codec.name : "SBC", pk.rate_hz / 1000);
    note_event("Playing on %s", ini->name[0] ? ini->name : "the headset");

    samples = 0;
    xq_bad_s = xq_low_s = 0;
    xq_drops = btlink_tx_dropped(link);
    t_start = t_stat = now_ms();
    memcpy(g_stream_addr, ini->addr, 6);
    g_switch_req = 0;
    g_stream_up = 1;
    log_defer_rotate(1);
    g_bg_pages = 0;               /* a new drop gets a fresh, bounded set of pages */
    g_rest_resume = g_rest_wake = g_rest_stop = 0;
    for (;;) {
        int nframes, req_vol = -1, req_disc = 0, changed = 0, req_codec = -1, req_ldacq = -1;
        hb_codecpol_act cact = { -1, 0, 0 };
        float peak = 0.f;
        long now, ahead_ms;

        if (hb_stop_requested()) { rc = RUN_STOP; break; }
        if (btlink_pump(link, 1) < 0 || !btlink_is_up(link)) {
            /* 0x13 remote user: buds went in the case or were switched
             * off, a disconnect, not a reason to page. 0x08 supervision
             * timeout is the radio link lost (out of range, interference):
             * the normal rejoin runs, like any other drop. */
            int dr = btlink_last_disc_reason();
            if (hb_drop_is_away(dr)) {
                note_event("Headset turned off");
                set_why("away");
                rc = RUN_AWAY;
            } else if (dr == 0x08) {
                log_line("stream: link lost (supervision timeout), rejoining");
                note_event("Connection lost");
                set_why("dropped");
                rc = RUN_DROPPED;
            } else {
                note_event("Connection lost");
                set_why("dropped");
                rc = RUN_DROPPED;
            }
            break;
        }
        if (av.remote_closed || !btlink_chan_is_open(link, av.media_scid)) {
            /* Placing a bud in the case often closes AVDTP while ACL is still
             * up. Wait for a real HCI hang-up (lid close / power-off). If the
             * media channel comes back, keep streaming. */
            long media_t0 = now_ms();
            int decided = 0;
            log_line("stream: media closed, waiting for HCI hang-up or media back");
            note_event("Headset pausing");
            while (now_ms() - media_t0 < 3500) {
                if (hb_stop_requested()) { rc = RUN_STOP; decided = 1; break; }
                if (btlink_pump(link, 20) < 0 || !btlink_is_up(link)) {
                    int dr = btlink_last_disc_reason();
                    if (hb_drop_is_away(dr)) {
                        note_event("Headset turned off");
                        set_why("away");
                        rc = RUN_AWAY;
                    } else {
                        note_event("Connection lost");
                        set_why("dropped");
                        rc = RUN_DROPPED;
                    }
                    decided = 1;
                    break;
                }
                if (!av.remote_closed && btlink_chan_is_open(link, av.media_scid)) {
                    log_line("stream: media back, continuing");
                    note_event("Headset is back");
                    decided = 2; /* continue outer for */
                    break;
                }
                /* Apply disconnect / pause while we wait. */
                {
                    int req_disc = 0;
                    CTL_LOCK(&g_ctl);
                    req_disc = g_ctl.req_disconnect;
                    if (req_disc) g_ctl.req_disconnect = 0;
                    CTL_UNLOCK(&g_ctl);
                    if (req_disc) {
                        note_event("Disconnected");
                        set_why("off");
                        rc = RUN_PAUSED;
                        decided = 1;
                        break;
                    }
                }
            }
            if (decided == 2) continue;
            if (!decided) {
                /* Lid closed without a clean 0x13, or media stayed down. */
                note_event("Headset turned off");
                set_why("away");
                rc = RUN_AWAY;
            }
            break;
        }
        if (btlink_media_rebind_due(link, av.media_scid))
            (void)avdtp_rebind(&av);
        /* #40: credits still come back but no media packet has gone out for
         * 3 s (page said Streaming, headset silent). Restart the stream once
         * (SUSPEND+START); if it is still silent 3 s later, rejoin. */
        if (pk.fails > 0 && now_ms() - pk.last_ok_ms > 3000) {
            if (pk.wd_rebinds++ == 0) {
                log_line("stream: no media sent for 3 s (%d failed sends), restarting the stream", pk.fails);
                (void)avdtp_rebind(&av);
                pk.last_ok_ms = now_ms();
            } else {
                log_line("stream: still no media after a restart, rejoining");
                note_event("Audio stalled");
                set_why("quiet");
                rc = RUN_DROPPED;
                break;
            }
        }
        if (btlink_ms_since_credit(link) > 4000) {
            log_line("stream: no packet acknowledged for 4 s, link lost");
            note_event("Connection lost");
            set_why("quiet");
            rc = RUN_DROPPED;
            break;
        }

        /* Web requests + headset volume (cheap; under the lock). */
        {
            int v, do_rename;
            btlink_avrcp_key_flush(link);         /* earbud / volume keys reach the headset */
            v = btlink_avrcp_volume(link, &changed);
            avst = btlink_avrcp_state(link);
            CTL_LOCK(&g_ctl);
            if (g_ctl.req_reset || g_ctl.req_adapter) {
                int ad = g_ctl.req_adapter;
                g_ctl.req_reset = 0;
                /* leave req_adapter set so the outer loop reopens the controller */
                CTL_UNLOCK(&g_ctl);
                note_event(ad ? "Switching Bluetooth adapter" : "Connection reset");
                if (ad) g_ad_switch_live = 1;   /* reopen_bt lets the headset settle */
                /* No btlink_disconnect here: done: closes AVDTP first (AV_CLOSE),
                 * then L2CAP and our ACL, like the Disconnect button. Cutting
                 * the link first skipped AV_CLOSE, and some headsets took that
                 * as a drop and kept calling the old adapter. */
                set_why("off");
                rc = RUN_AWAY;
                break;
            }
            if (!vol_applied && (avst & 1) && (avst & 6)) {
                /* Volume control is up: the volume this headset was left at
                 * by the user, else 50 %. A page move meanwhile wins. */
                vol_applied = 1;
                if (g_ctl.req_hs_volume < 0) {
                    g_ctl.req_hs_volume = hb_prefs_hs_volume(&g_prefs);
                    if (g_ctl.req_hs_volume < 0)
                        g_ctl.req_hs_volume = 102;   /* 80 % of 127 */
                    vol_auto = 1;
                }
            }
            req_vol = g_ctl.req_hs_volume;
            g_ctl.req_hs_volume = -1;
            req_disc = g_ctl.req_disconnect;
            g_ctl.req_disconnect = 0;
            /* Bit 0: channel open, or the headset has registered / reported
             * volume (avrcp_reported). Same test as the status chip, so a
             * live percentage cannot sit next to "not connected". */
            if (avst & 1) g_ctl.hs_volume = v;
            else g_ctl.hs_volume = -1;
            if (req_vol >= 0) g_ctl.hs_volume = req_vol;
            /* The headset applies its own volume (it took SetAbsoluteVolume or
             * answered our registration): software gain stays at the base,
             * else the level would be lowered twice. Otherwise the headset
             * volume scales the software gain. */
            hs_vol = (avst & 8) ? -1 : (avst & 2) || req_vol >= 0 ? g_ctl.hs_volume : -1;
            gain_pct = g_ctl.gain_pct;
            muted = g_ctl.muted;
            tone = g_ctl.tone || tone_file;
            {
                /* Buffer target in effect: the slider, stepped back while a
                 * low target makes the link drop (hb_lat_backoff). */
                int want_q;
                if (g_ctl.latency_auto != la_on) {
                    la_on = g_ctl.latency_auto;
                    hb_lat_auto_init(&la, g_prefs_have ? g_prefs.lat_learned : 0);
                    la_drops = btlink_tx_dropped(link);
                }
                want_q = la_on ? la.cur_ms : hb_lat_effective(&bo, g_ctl.latency_ms);
                if (lenc && want_q < HB_LDAC_MIN_QUEUE_MS)
                    want_q = HB_LDAC_MIN_QUEUE_MS;
                if (acenc && want_q < HB_AAC_MIN_QUEUE_MS)
                    want_q = HB_AAC_MIN_QUEUE_MS;
                g_ctl.lat_auto_ms = la_on ? want_q : 0;
                if (want_q != pk.queue_ms) {
                    pk.queue_ms = want_q;
                    lat_changed = 1;
                }
            }
            hb_codecpol_tick(&cpol, g_ctl.codec_pref, want_codec, av.codec.codec,
                             av.codec.avail, av.acc_scan, pk.pkts, &cact);
            req_codec = cact.req_codec;
            if (lenc && g_ctl.ldac_q != ldac_q_live) req_ldacq = g_ctl.ldac_q;
            if (g_ctl.eq_seq != eq_seq) {
                int on = g_ctl.eq_on, db[HB_EQ_NB];
                memcpy(db, g_ctl.eq_db, sizeof db);
                eq_seq = g_ctl.eq_seq;
                hb_eq_set(&eq, on, db, scfg.sample_rate);
            }
            if (g_ctl.night != night.on) {
                hb_night_set(&night, g_ctl.night);
                ctl_event_locked(&g_ctl, night.on ? "Night mode on" : "Night mode off");
            }
            g_ctl.night_db10 = hb_night_gain_db10(&night);
            if (g_rest_stop) {
                g_rest_stop = 0;
                rest_now = 1;
            }
            g_ctl.avrcp = avst;
            g_ctl.hs_moves = btlink_avrcp_headset_moves(link);
            btlink_avrcp_seek_volume(link, g_ctl.key_vol);
            do_rename = g_ctl.req_rename;
            CTL_UNLOCK(&g_ctl);
            if (do_rename) apply_rename(ini);
            if (cact.rescan && avdtp_rescan_codecs(&av)) {
                CTL_LOCK(&g_ctl);
                g_ctl.codec_avail = av.codec.avail;
                CTL_UNLOCK(&g_ctl);
                log_line("codec: late scan, headset now offers %s%s%s",
                         (av.codec.avail & (1 << HB_CODEC_AAC)) ? "AAC " : "",
                         (av.codec.avail & (1 << HB_CODEC_LDAC)) ? "LDAC " : "",
                         (av.codec.avail & (1 << HB_CODEC_LHDC)) ? "LHDC" : "");
            }
            if (cact.auto_aac && cs_want < 0) {
                log_line("codec: Auto and the headset offers AAC — switching from %s in place",
                         av.codec.name ? av.codec.name : "SBC");
                cs_want = HB_CODEC_AUTO;
                cs_no_xq = g_prefs.auto_no_xq;
            }
            if (changed) {
                log_line("stream: headset volume %d/127 -> gain", v);
                /* Moved on the headset itself: next time it starts there too
                 * (saved with the next status tick, not on every step). */
                if (g_prefs_have && !g_game_applied[0] && req_vol < 0 && g_prefs.hs_vol != v) {
                    g_prefs.hs_vol = v;
                    hs_dirty = 1;
                }
            }
            if (req_vol >= 0) {
                btlink_avrcp_set_volume(link, req_vol);
                if (vol_auto) {
                    log_line("stream: headset volume %d/127 (%s)", req_vol,
                             g_prefs.hs_vol >= 0 ? "set by you before" : "default 80%");
                    vol_auto = 0;
                } else if (g_prefs_have && !g_game_applied[0] && g_prefs.hs_vol != req_vol) {
                    g_prefs.hs_vol = req_vol;      /* moved on the page: kept for it */
                    prefs_save();
                }
            }
            gain_milli = ctl_effective_gain_milli(gain_pct, muted, hs_vol);
            if (lat_changed) {
                /* New latency target: packet size and queue follow now. */
                int pkt_ms;
                lat_changed = 0;
                packer_size(&pk);
                pkt_ms = pk.per_pkt * pk.samples_per * 1000 / pk.rate_hz;
                btlink_set_media_cap(link, hb_media_queue_cap(pkt_ms, pk.queue_ms));
                log_line("stream: latency target %d ms — %d frames/packet, media queue %d packets (~%d ms)",
                         pk.queue_ms, pk.per_pkt, btlink_media_cap(link), btlink_media_cap(link) * pkt_ms);
            }
        }
        if (req_ldacq >= 0) {
            ldac_q_live = req_ldacq;
            hb_ldac_abr_init(&pk.labr, ldac_q_live, now_ms());
            if (hb_ldac_set_step(lenc, pk.labr.cur) == 0)
                log_line("ldac: preset %s, starting at %d kbps",
                         ldac_q_live == 0 ? "HQ" : ldac_q_live == 1 ? "SQ" : "MQ",
                         hb_ldac_kbps_now(lenc));
        }
        if (req_codec >= 0) {
            log_line("stream: codec %s picked on the page", hb_codec_key(req_codec));
            cs_want = req_codec;
            cs_no_xq = g_prefs.auto_no_xq;
        }
        if (cs_want >= 0) {
            /* New codec = new AVDTP configuration. Done on the open link
             * (no disconnect: some headsets, the Xbox one included, do not
             * answer pages for minutes after we drop them). Auto is plain
             * SBC, so SBC <-> Auto with the same live codec is a no-op
             * (no toast / no stream restart). */
            int resolved = hb_codecpol_resolve(cs_want, av.codec.avail);
            want_codec = cs_want;
            if (av.codec.codec == resolved) {
                log_line("stream: codec %s already live, skip switch", hb_codec_key(cs_want));
                cs_want = -1;
            } else {
                int ok, ask = cs_want;
                persist_gain_if_dirty();
                ok = codec_switch_in_place(&av, link, cs_want, cs_no_xq);
                cs_want = -1;
                /* Some sinks (WH-1000XM4) answer a new media channel opened
                 * by an in-place AVDTP switch with a 440-byte L2CAP MTU, too
                 * small for LDAC, so it fell back to SBC. A fresh connection
                 * negotiates 895 and LDAC at 990 kbps. */
                if (ok && ask == HB_CODEC_LDAC && av.codec.codec != HB_CODEC_LDAC) {
                    log_line("switch: LDAC fell back to %s (in-place media MTU); reconnecting to get LDAC",
                             av.codec.name ? av.codec.name : "SBC");
                    ok = 0;
                }
                if (ok) {
                    sbc_encoder_close(enc);
                    enc = NULL;
                    hb_ldac_close(lenc);
                    lenc = NULL;
                    lhdc_enc_close(henc);
                    henc = NULL;
                    hb_aac_enc_close(acenc);
                    acenc = NULL;
                    switched = 1;
                    goto stream_setup;
                }
                note_event("Lost the headset while changing quality, reconnecting");
                memset(&g_pending, 0, sizeof g_pending);
                g_pending.kind = CMD_RECONNECT;
                rc = RUN_SWITCH;
                break;
            }
        }
        if (g_switch_req) {
            int bi = paired_find(g_paired, g_npaired, g_switch_addr);
            long age = acl_track_request_age(g_switch_addr, now_ms());
            if (bi >= 0 && age >= 0 && age < ACL_REQ_PENDING_MS) {
                memcpy(switch_from, ini->addr, 6);
                note_event("Switching to %s, %s disconnected",
                           g_paired[bi].name[0] ? g_paired[bi].name : "the other headset",
                           ini->name[0] ? ini->name : "the headset");
                rc = RUN_SWITCH_IN;
                break;
            }
            g_switch_req = 0;                  /* gone meanwhile */
        }
        if (rest_now) {
            /* Rest mode on the way: stop the headset cleanly now (same
             * teardown as Disconnect), main brings it back after the wake. */
            note_event("Rest mode, headset paused until the console wakes");
            set_why("rest");
            g_rest_resume = 1;
            rc = RUN_PAUSED;
            break;
        }
        if (req_disc) {
            note_event("Disconnected");
            set_why("off");
            rc = RUN_PAUSED;
            break;
        }

        /* Real-time pacing: never run more than ~40 ms ahead of the audio
         * clock (1024 frames at 48 kHz = 21.3 ms). */
        now = now_ms();
        ahead_ms = samples * 1000L / scfg.sample_rate - (now - t_start);
        if (ahead_ms > 40) {
            (void)btlink_pump(link, (int)(ahead_ms - 40 > 10 ? 10 : ahead_ms - 40));
            continue;
        }
        if (ahead_ms < -300) {           /* fell behind (stall): resync */
            t_start = now - samples * 1000L / scfg.sample_rate;
        }

        nframes = avcap2_session_read_s16(cap, pcm, PCM_CAP_FRAMES, &peak);
        if (nframes > 0) {
            reads_ok++;
            if (peak > peak_seen) peak_seen = peak;
        } else {
            /* No capture data: keep the clock running with silence, only
             * once we are behind the audio clock. */
            if (nframes == 0) reads_empty++;
            if (ahead_ms > 0) { usleep(1000); continue; }
            nframes = PCM_CAP_FRAMES / 4;      /* silence keeps the sink fed */
            fill_tone_s16(pcm, nframes, scfg.sample_rate, &tone_phase, 0.f);
        }
        if (tone) {
            /* Tone is fixed -6 dB; only mute applies. */
            fill_sine_1k(pcm, nframes, scfg.sample_rate, &sine_phase);
            if (muted) memset(pcm, 0, (size_t)nframes * 4);
            out_peak = muted ? 0 : 500;
        } else {
            int op;
            hb_night_process(&night, pcm, nframes);      /* before EQ / gain / limiter */
            op = gain_apply_soft_eq(pcm, nframes * 2, gain_milli, &eq);
            if (op > out_peak) out_peak = op;
        }
        if (!packer_feed(&pk, pcm, nframes)) break;
        samples += nframes;

        if (now - t_stat >= 1000) {
            {
                int pkt_ms = pk.per_pkt * pk.samples_per * 1000 / pk.rate_hz;
                int q10 = pk.bl_n > 0 ? (int)(pk.bl_sum * 10 / pk.bl_n) : 0;
                /* The sink's delay report survives a re-setup of the same
                 * headset (SET_CONFIGURATION clears it and many sinks only
                 * report once): a OnePlus Buds Pro 3 showed 308 ms, then
                 * the 150 ms default. Only another headset forgets it. */
                static unsigned char sink_addr[6];
                static int sink_last_x10;
                int sx = av.delay_on ? av.sink_delay_x10 : 0;
                if (memcmp(sink_addr, ini->addr, 6)) {
                    memcpy(sink_addr, ini->addr, 6);
                    sink_last_x10 = 0;
                }
                if (sx > 0) sink_last_x10 = sx;
                else sx = sink_last_x10;
                hb_latency_estimate(&lat, pkt_ms, q10, (int)btlink_acl_gap_avg(link), sx);
                pk.bl_sum = pk.bl_n = 0;
            }
            /* LHDC quality and AAC bit rate steps share one loop: step down
             * on drops or a full queue, probe back up after clean seconds. */
            if (pk.henc || (pk.acenc && pk.lq_max > 0)) {
                long drops = btlink_tx_dropped(link);
                int backlog = btlink_tx_backlog(link);
                int cap = btlink_media_cap(link);
                int q = pk.lq;
                int newdrops = drops > pk.l_last_drops ? (int)(drops - pk.l_last_drops) : 0;
                int bad = newdrops > 0 || backlog >= cap;
                int oldq = q;
                pk.l_last_drops = drops;
                if (pk.l_grace_s > 0) {
                    pk.l_grace_s--;
                    pk.l_stable_s = 0;
                } else if (bad) {
                    int step = newdrops >= 8 ? 2 : 1;
                    q -= step;
                    if (q < pk.lq_min) q = pk.lq_min;
                    if (pk.l_ceiling > q) pk.l_ceiling = q;
                    pk.l_grace_s = 2;
                    pk.l_stable_s = 0;
                    pk.l_ceiling_s = 0;
                    pk.l_backoff_s *= 2;
                    if (pk.l_backoff_s > 60) pk.l_backoff_s = 60;
                } else if (backlog < cap / 2) {
                    if (++pk.l_ceiling_s >= 120 && pk.l_ceiling < pk.lq_max) {
                        pk.l_ceiling++;
                        pk.l_ceiling_s = 0;
                    }
                    if (++pk.l_stable_s >= pk.l_backoff_s && q < pk.l_ceiling) {
                        q++;
                        pk.l_stable_s = 0;
                        pk.l_backoff_s /= 2;
                        if (pk.l_backoff_s < 10) pk.l_backoff_s = 10;
                    }
                } else {
                    pk.l_stable_s = 0;
                }
                if (q != oldq && pk.acenc) {
                    if (hb_aac_enc_set_bitrate(pk.acenc, pk.aac_lv[q])) {
                        log_line("media: AAC %d -> %d kbps (%s, backlog %d/%d, dropped +%d, next probe in %d s)",
                                 pk.aac_lv[oldq] / 1000, pk.aac_lv[q] / 1000,
                                 bad ? "backoff" : "probe", backlog, cap, newdrops, pk.l_backoff_s);
                        pk.lq = q;
                        packer_size(&pk);
                    }
                } else if (q != oldq && lhdc_enc_set_quality(pk.henc, q)) {
                    log_line("media: LHDC %d -> %d kbps (%s, backlog %d/%d, dropped +%d, next probe in %d s)",
                             lhdc_quality_kbps(oldq), lhdc_enc_kbps(pk.henc),
                             bad ? "backoff" : "probe", backlog, cap, newdrops, pk.l_backoff_s);
                    pk.lq = q;
                    packer_size(&pk);
                }
            }
            log_line("stream: pkts=%ld sbc=%ld reads ok=%ld empty=%ld peak=%.4f "
                     "out=%.3f gain=%.2f hs=%d backlog=%d bitpool=%d frames/pkt=%d (mtu %d, frame %d B) dropped=%ld",
                     pk.pkts, pk.frames,
                     reads_ok, reads_empty, (double)peak_seen, out_peak / 1000.0,
                     gain_milli / 1000.0, hs_vol, btlink_tx_backlog(link),
                     (pk.lenc || pk.henc || pk.acenc) ? 0 : sbc_encoder_bitpool(enc), pk.per_pkt, pk.mtu,
                     pk.fsz, btlink_tx_dropped(link));
            CTL_LOCK(&g_ctl);
            g_ctl.pkts = pk.pkts;
            g_ctl.frames = pk.frames;
            g_ctl.empty_reads = reads_empty;
            g_ctl.peak_milli = (int)(peak_seen * 1000.f);
            g_ctl.out_peak_milli = out_peak;
            g_ctl.backlog = btlink_tx_backlog(link);
            g_ctl.bitpool = (pk.lenc || pk.henc || pk.acenc) ? 0 : sbc_encoder_bitpool(enc);
            g_ctl.kbps = pk.acenc ? hb_aac_enc_bitrate(pk.acenc) / 1000 : pk.henc ? lhdc_enc_kbps(pk.henc) : pk.lenc ? hb_ldac_kbps_now(lenc) : (int)((unsigned long)pk.fsz * (unsigned long)scfg.sample_rate / 16000UL);
            g_ctl.per_packet = pk.per_pkt;
            g_ctl.dropped = btlink_tx_dropped(link);
            g_ctl.audio_src = avcap2_session_usb(cap) ? 1 : 2;
            g_ctl.bitpool_lo = pk.henc ? 0 : pk.rate.lo;
            g_ctl.bitpool_hi = pk.henc ? 0 : pk.rate.hi;
            g_ctl.uptime_s = (now - t_start) / 1000;
            g_ctl.lat_total = lat.total_ms;
            g_ctl.lat_capture = lat.capture_ms;
            g_ctl.lat_packet = lat.packet_ms;
            g_ctl.lat_queue = lat.queue_ms;
            g_ctl.lat_radio = lat.radio_ms;
            g_ctl.lat_sink = lat.sink_ms;
            g_ctl.lat_sink_reported = lat.sink_reported;
            {
                /* Headset extras for the page: battery, link meter. */
                int rssi, lqv, dpm = hb_linkq_drops_per_min(&lq, btlink_tx_dropped(link), now);
                btlink_link_quality(link, &rssi, &lqv);
                g_ctl.battery = btlink_avrcp_battery(link);
                g_ctl.batt_pct = btlink_hfp_battery(link);
                g_ctl.batt_src = btlink_hfp_battery_src(link);
                g_ctl.batt_chg = btlink_hfp_battery_chg(link);
                {
                    /* Volume fallback: while the page is open (it polls
                     * /api/status) and the headset has sent no volume report
                     * for 3 s, ask it again, at most every 3 s. Page closed:
                     * no extra traffic (DualSense-friendly). */
                    static const btlink *vq_link;
                    static unsigned long vq_polls, vq_reports;
                    static long vq_page_t, vq_rep_t, vq_last;
                    unsigned long cmds, rsps, rep;
                    int refused;
                    if (vq_link != link) {
                        vq_link = link; vq_polls = g_ctl.status_polls; vq_reports = 0;
                        vq_page_t = 0; vq_rep_t = now; vq_last = now;
                    }
                    if (g_ctl.status_polls != vq_polls) { vq_polls = g_ctl.status_polls; vq_page_t = now; }
                    btlink_avrcp_stats(link, &cmds, &rsps, &rep, &refused);
                    if (rep != vq_reports) { vq_reports = rep; vq_rep_t = now; }
                    if (vq_page_t && now - vq_page_t < HB_VOLQ_PAGE_MS && now - vq_rep_t >= HB_VOLQ_MS &&
                        now - vq_last >= HB_VOLQ_MS && btlink_avrcp_requery(link))
                        vq_last = now;
                    diag_set("avrcp", "rx commands %lu, responses %lu, volume reports %lu%s", cmds, rsps, rep,
                             refused ? ", headset refused volume registration" : "");
                }
                {
                    /* Nothing from HFP or AVRCP a few seconds into the stream:
                     * the page says the headset does not show it. */
                    static const btlink *batt_link;
                    static long batt_since;
                    if (batt_link != link) { batt_link = link; batt_since = now; }
                    g_ctl.batt_none = g_ctl.batt_pct < 0 && g_ctl.battery < 0 &&
                                      now - batt_since > HB_BATT_WAIT_MS;
                }
                {
                    int b = g_ctl.battery,
                        warn = hb_batt_alert_step(&balert, g_ctl.batt_pct >= 0 ? g_ctl.batt_pct : avrcp_battery_level(b),
                                                  b == AVRCP_BATT_EXTERNAL || b == AVRCP_BATT_FULL);
                    if (warn) {
                        char evl[HB_EVENT_LEN];
                        g_ctl.batt_alert = warn;
                        g_ctl.batt_alert_seq++;
                        snprintf(evl, sizeof evl, "Headset battery at %d%%", warn);
                        ctl_event_locked(&g_ctl, evl);
                    }
                }
                g_ctl.link_rssi = rssi;
                g_ctl.link_lq = lqv;
                g_ctl.drops_min = dpm;
                g_ctl.link_score = hb_linkq_score(rssi, lqv, dpm,
                                                  btlink_tx_backlog(link) > HB_RATE_SLACK ? btlink_tx_backlog(link) - HB_RATE_SLACK : 0,
                                                  btlink_media_cap(link));
                if (la_on) {
                    /* Auto: one step per status second, from the packets
                     * dropped since the last one. */
                    long dr = btlink_tx_dropped(link);
                    int ch, was = la.cur_ms, was_bad = la.link_bad, reverted = 0;
                    /* Full queue and still dropping for 5 s: every packet
                     * waits the whole buffer and the stall never clears. Start
                     * the queue fresh (half full) so it recovers quickly. */
                    if (dr > la_drops && btlink_tx_backlog(link) >= btlink_media_cap(link) - 1) {
                        if (++la_full_s >= 5) {
                            int gone = btlink_media_trim(link, btlink_media_cap(link) / 2);
                            log_line("latency: queue full and dropping for 5 s - %d old packets dropped to recover", gone);
                            la_full_s = 0;
                        }
                    } else {
                        la_full_s = 0;
                    }
                    (void)hb_lat_auto_tick(&la, dr >= la_drops ? (int)(dr - la_drops) : 0, &ch);
                    la_drops = dr;
                    g_ctl.lat_auto_ms = la.cur_ms;
                    if (la.link_bad && !was_bad) {
                        unsigned long lsent, lcred;
                        int llim;
                        btlink_tx_counters(link, &lsent, &lcred, &llim);
                        log_line("latency: auto: %d drops/min with RSSI %d, LQ %d: the link cannot carry "
                                 "the stream (credits %lu of %lu sent, limit %d), buffer kept at %d ms",
                                 dpm, rssi, lqv, lcred, lsent, llim, la.cur_ms);
                        ctl_event_locked(&g_ctl, "Dropouts come from the link, not the buffer");
                    }
                    if (la.recover) {
                        /* A step down flooded: back up at once and start the
                         * queue fresh so it is clean in seconds, not minutes. */
                        int gone = btlink_media_trim(link, btlink_media_cap(link) / 2);
                        char evl[HB_EVENT_LEN];
                        la.recover = 0;
                        la_full_s = 0;
                        reverted = 1;
                        log_line("latency: auto: drops right after stepping down to %d ms - back to %d ms, "
                                 "not below it again this stream (%d queued packets dropped to recover)",
                                 was, la.cur_ms, gone);
                        snprintf(evl, sizeof evl, "Audio dropped at %d ms, back to %d ms (Auto)", was, la.cur_ms);
                        ctl_event_locked(&g_ctl, evl);
                    }
                    if (ch) {
                        log_line("latency: auto %d -> %d ms (%s)", was, la.cur_ms,
                                 ch > 0 ? "drops" : la.link_bad ? "link problem, a bigger buffer does not help"
                                                    : "clean link, trying lower");
                        if (ch > 0 && !reverted) {
                            char evl[HB_EVENT_LEN];
                            snprintf(evl, sizeof evl, "Audio dropped, latency raised to %d ms (Auto)", la.cur_ms);
                            ctl_event_locked(&g_ctl, evl);
                        }
                        {
                            /* Next time it starts here; not a level a bad
                             * link pushed it to (link problem or above 250). */
                            int keep = la.link_bad || la.cur_ms > HB_LAT_AUTO_TRUST_MS ? 0 : la.cur_ms;
                            if (g_prefs_have && g_prefs.lat_learned != keep) {
                                g_prefs.lat_learned = keep;
                                hs_dirty = 1;
                            }
                        }
                    }
                }
                {
                    /* Self-recovery from a flood the buffer cannot fix (the
                     * Coral CM835 on 9317a4b: clean for a minute, then 350 to
                     * 650 drops/min at RSSI -28 whatever the buffer, Auto off
                     * at 253 ms too). The sender, not the radio range:
                     * 1) after 10 s: fresh queue and packet tuner;
                     * 2) 20 s later still flooding: the stream is set up
                     *    again on the open link (as for a codec change),
                     *    at most twice per connection. */
                    int flood = dpm >= 180 && (rssi == 0 || rssi > -70);
                    if (!flood) {
                        fl_s = 0;
                        fl_stage = 0;
                    } else if (++fl_s == 10 && fl_stage == 0) {
                        int gone = btlink_media_trim(link, btlink_media_cap(link) / 2);
                        hb_tune_init(&pk.tune);
                        packer_size(&pk);
                        fl_stage = 1;
                        log_line("stream: %d drops/min for 10 s at RSSI %d - fresh queue (%d dropped) and packet tuner, "
                                 "%d frames/packet, bitpool %d", dpm, rssi, gone, pk.per_pkt,
                                 (pk.lenc || pk.henc || pk.acenc) ? 0 : sbc_encoder_bitpool(enc));
                        ctl_event_locked(&g_ctl, "Audio keeps dropping, resetting the audio queue");
                    } else if (fl_s >= 30 && fl_stage == 1) {
                        fl_stage = 2;
                        if (fl_restarts < 2 && cs_want < 0) {
                            fl_restarts++;
                            cs_want = av.codec.codec;     /* set up again in place on the next pass */
                            cs_no_xq = g_prefs.auto_no_xq;
                            log_line("stream: still %d drops/min 20 s later - setting the stream up again (%d of 2)",
                                     dpm, fl_restarts);
                            ctl_event_locked(&g_ctl, "Audio keeps dropping, restarting the stream");
                        } else {
                            log_line("stream: still %d drops/min - no more restarts this connection", dpm);
                        }
                    }
                }
                if (la_on) {
                    /* Auto owns the buffer: the slider step-back is off. */
                    hb_lat_backoff_init(&bo);
                    g_ctl.lat_backoff_ms = 0;
                } else {
                    int was = bo.extra_ms;
                    (void)hb_lat_backoff_tick(&bo, g_ctl.latency_ms, dpm);
                    if (bo.extra_ms != was) {
                        char evl[HB_EVENT_LEN];
                        g_ctl.lat_backoff_ms = bo.extra_ms;
                        if (bo.extra_ms > was)
                            snprintf(evl, sizeof evl, "Weak signal, latency raised by %d ms for now", bo.extra_ms);
                        else if (bo.extra_ms)
                            snprintf(evl, sizeof evl, "Signal better, latency %d ms above your setting", bo.extra_ms);
                        else
                            snprintf(evl, sizeof evl, "Signal good, latency back to your setting");
                        ctl_event_locked(&g_ctl, evl);
                    }
                }
                if (pk.queue_ms != HB_QUEUE_LOW_MS) {   /* only the delay AT the 200 ms default */
                    lat_sum = 0;
                    lat_n = 0;
                } else if (now - t_start > 8000) {
                    /* the delay at the default 200 ms buffer, to show what a
                     * lower target saves */
                    lat_sum += lat.total_ms;
                    if (++lat_n >= 5) {
                        g_ctl.lat_normal_ms = (int)(lat_sum / lat_n);
                        lat_sum = 0;
                        lat_n = 0;
                    }
                }
            }
            CTL_UNLOCK(&g_ctl);
            if (hs_dirty) {
                hs_dirty = 0;
                prefs_save();
            }
            bg_tick(ini);
            tune_link(&pk, now);
            if (!pk.lenc && !pk.henc && hb_rate_settled(&pk.rate, now)) {
                int bp = sbc_encoder_bitpool(enc);
                if (bp > 0 && (bp != g_prefs.held_bp || av.codec.codec != g_prefs.held_codec)) {
                    if (++settle_s >= 15) {
                        g_prefs.held_codec = av.codec.codec;
                        g_prefs.held_bp = bp;
                        prefs_save();
                        log_line("prefs: this link holds %s at bitpool %d",
                                 hb_codec_key(av.codec.codec), bp);
                    }
                }
            } else {
                settle_s = 0;
            }
            if (want_codec == HB_CODEC_AUTO && av.codec.codec == HB_CODEC_SBC_XQ) {
                /* Auto picked SBC-XQ but the link cannot carry it: still
                 * dropping at the bottom of the range for 10 s. Remember that
                 * for this headset and reconnect with plain SBC. */
                long d = btlink_tx_dropped(link);
                xq_bad_s = (d > xq_drops && pk.rate.cur <= pk.rate.lo + 2) ? xq_bad_s + 1 : 0;
                xq_drops = d;
                /* Holding but far below its 38: dual channel at under 30 per
                 * channel sounds worse than joint stereo SBC at 51-53. */
                xq_low_s = pk.rate.cur < HB_XQ_LOW_BP ? xq_low_s + 1 : 0;
                if (xq_low_s >= 30) {
                    log_line("stream: SBC-XQ stuck at bitpool %d (under %d)", pk.rate.cur, HB_XQ_LOW_BP);
                    CTL_LOCK(&g_ctl);
                    g_ctl.xq_low = 1;
                    CTL_UNLOCK(&g_ctl);
                    xq_bad_s = 10;
                }
                if (xq_bad_s >= 10) {
                    note_event("Best quality was unstable, using standard quality for this headset");
                    g_prefs.auto_no_xq = 1;
                    prefs_save();
                    cs_want = HB_CODEC_AUTO;      /* switched in place on the next pass */
                    cs_no_xq = 1;
                    xq_bad_s = 0;
                }
            }
            peak_seen = 0.f;
            out_peak = 0;
            t_stat = now;
            if (tone_file != file_exists(TONE_PATH)) {
                tone_file = !tone_file;
                log_line("stream: tone file %s", tone_file ? "present" : "removed");
            }
            persist_gain_if_dirty();
            {
                hb_cmd c;
                if (poll_cmd(&c, ini)) {
                    int same = c.kind == CMD_ADDR && !memcmp(c.addr, ini->addr, 6);
                    if (c.kind == CMD_FORGET_CUR) {
                        note_event("Disconnecting %s to forget it", ini->name[0] ? ini->name : "the headset");
                        memcpy(forget_addr, c.addr, 6);
                        rc = RUN_FORGOT;
                        break;
                    } else if (c.kind == CMD_SCAN && c.user) {
                        /* Scan / Add headset while streaming: no inquiry next to
                         * a live stream (the radio is shared with the DualSense,
                         * it could drop the pad). The page says the same. */
                        note_event("Disconnect %s first to add a new headset",
                                   ini->name[0] ? ini->name : "the headset");
                    } else if (c.kind == CMD_SCAN) {
                        /* A page load asks for a refresh scan. Don't drop a live headset for it. */
                        log_line("scan: refresh scan while the headset is up, not dropping it");
                    } else if (!same && c.kind != CMD_NONE) {
                        log_line("stream: switching on request from the page — closing the current headset first");
                        if (c.kind == CMD_ADDR) want_device(c.addr);
                        g_pending = c;
                        rc = RUN_SWITCH;
                        break;
                    }
                }
            }
        }
    }
    log_line("stream: ended — pkts=%ld sbc=%ld reads ok=%ld empty=%ld",
             pk.pkts, pk.frames, reads_ok, reads_empty);
    if (rc == RUN_DROPPED || rc == RUN_AWAY) {
        write_status("disconnected");
        ctl_set_state("disconnected", ini->name);
    }

done:
    if (cap) avcap2_session_close(cap);
    if (enc) sbc_encoder_close(enc);
    if (lenc) hb_ldac_close(lenc);
    lhdc_enc_close(henc);
    hb_aac_enc_close(acenc);
    if (av.link) avdtp_teardown(&av);
    if (link) {
        btlink_disconnect(link);
        if (g_ad_switch_live) g_ad_close_ok = btlink_last_close_confirmed() == 1;
        if ((rc == RUN_SWITCH || rc == RUN_SWITCH_IN || rc == RUN_PAUSED) && ini->ok)
            hb_dropped_note(&g_dropped, ini->addr, now_ms());   /* its callback: accepted + closed cleanly */
        if (rc == RUN_SWITCH || rc == RUN_SWITCH_IN) {
            /* Only one headset at a time: wait for the old link to be gone. */
            log_line("switch: old headset %s", btlink_last_close_confirmed()
                     ? "disconnected (confirmed)" : "close not confirmed — waiting 1 s");
            if (!btlink_last_close_confirmed()) usleep(1000 * 1000);
        }
        btlink_destroy(link);
    }
    g_stream_up = 0;
    log_defer_rotate(0);
    set_target(NULL);
    if (rc == RUN_DROPPED || rc == RUN_AWAY || rc == RUN_PAUSED || rc == RUN_SWITCH_IN) {
        /* Turned off / out of range / case, or Disconnect pressed: AVDTP,
         * AVRCP, L2CAP and our ACL handle went with the link above. Clear what outlives it, so the
         * next connection starts clean; the key and settings stay saved. */
        if (ini->ok) acl_track_request_clear(ini->addr);   /* a call from before the drop */
        g_av_fail_ms = 0;
        g_kept_link = 0;
        if (g_cs.step != HB_CS_IDLE) {
            log_line("stream: codec switch state cleared by the drop");
            g_cs.step = HB_CS_IDLE;
        }
        log_line("stream: link state cleared (headset stays saved)");
    }
    if (rc == RUN_FORGOT) {
        /* AVDTP closed, L2CAP closed, our ACL disconnected (0x13) and its
         * Disconnection Complete waited for above: now delete it. */
        log_line("saved: forgot a device (the current one) — after %s disconnect",
                 btlink_last_close_confirmed() == 1 ? "a confirmed" : "an unconfirmed");
        forget_device(forget_addr, ini, 1);
        note_event("Forgot the headset");
        memset(&g_pending, 0, sizeof g_pending);
        g_pending.kind = CMD_SCAN;         /* show the chooser, as before */
        write_status("scanning");
        ctl_set_state("scanning", NULL);
        CTL_LOCK(&g_ctl);
        g_ctl.device[0] = 0;
        CTL_UNLOCK(&g_ctl);
    }
    if (rc == RUN_SWITCH_IN) {
        /* A is fully down (same teardown as Disconnect) and held so it does
         * not call back over B. Now take B's waiting call. */
        int bi = paired_find(g_paired, g_npaired, g_switch_addr);
        hold_add(switch_from, 0);
        g_switch_req = 0;
        rc = RUN_SWITCH;
        if (bi >= 0) {
            headset_ini b = g_paired[bi];
            btlink *bl = NULL;
            unsigned bpsm = 0;
            b.ok = b.have_addr = 1;
            set_target(b.addr);
            if (listen_saved(hci, &b, &bl, &bpsm, 3000)) {
                *ini = b;
                keep_identity(ini);
                if (!headset_ini_save(ini)) log_line("saved: cannot write headset.ini");
                remember_device(ini);
                publish_saved(ini);
                g_ready = bl;
                g_ready_psm = bpsm;
                log_line("switch: %s is up", ini->name[0] ? ini->name : "the new headset");
            } else {
                log_line("switch: its call is gone — paging it");
                memset(&g_pending, 0, sizeof g_pending);
                g_pending.kind = CMD_ADDR;
                memcpy(g_pending.addr, b.addr, 6);
            }
            set_target(NULL);
        }
        if (!g_ready) {
            write_status("disconnected %s", ini->name[0] ? ini->name : "-");
            publish_saved(NULL);
            ctl_set_state("connecting", NULL);
        }
    } else if (rc == RUN_SWITCH) {
        write_status("disconnected %s", ini->name[0] ? ini->name : "-");
        publish_saved(NULL);
        ctl_set_state("connecting", NULL);
    }
    if (rc != RUN_STOP && hb_stop_requested()) rc = RUN_STOP;
    return rc;
}

/* Home-screen tile: registered when it is missing (so an icon deleted from
 * the home screen comes back by running the ELF again), on a tile version
 * bump or when its link changed. Otherwise left alone (#18: re-registering
 * every run reset all pkg icons).
 * second = another instance is already running: only (re)register, never
 * process remove_tile (the running instance did that). */
static void home_tile(int second)
{
    if (!second && access(RM_TILE_PATH, F_OK) == 0) {
        tile_uninstall();
        (void)diag_save();
        unlink(RM_TILE_PATH);
        { FILE *f = fopen(NO_TILE_PATH, "w"); if (f) fclose(f); }
    } else if (access(NO_TILE_PATH, F_OK) != 0 && access(RM_TILE_PATH, F_OK) != 0) {
        char u[200] = "";
        tile_report tr;
        FILE *f = fopen(TILE_URL_PATH, "r");
        if (f) {
            if (!fgets(u, sizeof u, f)) u[0] = 0;
            fclose(f);
            u[strcspn(u, "\r\n ")] = 0;
            if (!strcmp(u, "start")) u[0] = 0;
        }
        /* #41: the tile opens the port the page really got (6767 or the next free one). */
        if (!u[0]) snprintf(u, sizeof u, "http://127.0.0.1:%d/start", http_port());
        if (tile_install(u, &tr) != 0)
            notify("HearBridge: home-screen icon not added (%s, code %#x). Details: %s",
                   tr.failed ? tr.failed : "?", (unsigned)tr.code, second ? LOG_PATH : DIAG_PATH);
    } else {
        diag_set("tile", "disabled (%s exists)", NO_TILE_PATH);
    }
}

/* When Bluetooth cannot start, keep the web page (and
 * /api/diag) up until Stop is pressed or the stop file appears, instead of
 * exiting at once, so the report can be read from a phone or PC. */
static void bt_failed_wait(const char *status)
{
    write_status("%s", status);
    log_line("hearbridge: %s - page and /api/diag stay up until Stop", status);
    while (!hb_stop_requested()) usleep(500 * 1000);
}


/* 1 = g_ready is up. 2 = the page asked for something. 0 = stop. */
static int gentle_rejoin_(hci_t hci, headset_ini *ini);
static int gentle_rejoin_loop(hci_t hci, headset_ini *ini);
static int gentle_rejoin(hci_t hci, headset_ini *ini)
{
    int r;
    memcpy(g_rejoin_addr, ini->addr, 6);
    g_rejoining = 1;
    r = gentle_rejoin_(hci, ini);
    g_rejoining = 0;
    return r;
}
static int gentle_rejoin_(hci_t hci, headset_ini *ini)
{
    int r;
    /* Hold page scan once for the whole wait (no Read Scan Enable per
     * listen slice); a page lifts it. HCI events are read all the time, so
     * a saved headset calling in is always ours, never the console's. */
    btlink_page_scan_hold(hci, 1);
    r = gentle_rejoin_loop(hci, ini);
    if (!transport_dead(hci)) btlink_page_scan_hold(hci, 0);
    return r;
}
static int gentle_rejoin_loop(hci_t hci, headset_ini *ini)
{
    log_line("rejoin: waiting for the headset to connect in (%d of %d pages used)", g_bg_pages, HB_RE_PAGES);
    note_event("Waiting for the headset to come back");
    write_status("disconnected waiting for %s", ini->name[0] ? ini->name : "-");
    ctl_set_state("disconnected", ini->name);
    (void)woke_up();
    for (;;) {
        int listen, left, sit, j;
        if (hb_stop_requested()) return 0;
        if (transport_dead(hci)) return 0;    /* main reopens Bluetooth */
        if (woke_up()) {
            note_event("Console woke up, looking for the headset");
            g_bg_pages = 0;
        }
        bg_tick(ini);
        {
            int go = 0, reset = 0;
            CTL_LOCK(&g_ctl);
            reset = g_ctl.req_reset;
            if (g_ctl.req_adapter) { CTL_UNLOCK(&g_ctl); return 0; }  /* reopen at the top */
            CTL_UNLOCK(&g_ctl);
            if (reset) return 0;          /* idle path clears our page / ACL */
            {
                int off;
                CTL_LOCK(&g_ctl);
                off = g_ctl.paused || g_ctl.req_disconnect;
                g_ctl.req_disconnect = 0;
                if (off) g_ctl.paused = 1;
                CTL_UNLOCK(&g_ctl);
                if (off) {                /* Disconnect while it was coming back */
                    log_line("rejoin: stopped by Disconnect");
                    note_event("Disconnected");
                    set_why("off");
                    if (ini->ok) hold_add(ini->addr, 1);
                    return 0;
                }
            }
            CTL_LOCK(&g_ctl);
            go = g_ctl.req_connect;
            g_ctl.req_connect = 0;
            if (go) g_ctl.paused = 0;
            CTL_UNLOCK(&g_ctl);
            if (go && !g_pending.kind) {
                (void)poll_cmd(&g_pending, ini);
                if (!g_pending.kind) g_nhold = 0;
            }
            if (!go && poll_cmd(&g_pending, ini)) go = 1;
            if (go) {
                g_user_connect = 1;
                if (g_pending.kind != CMD_SCAN) g_bg_pages = 0;
                return 2;
            }
        }
        sit = !hb_re_paging(g_bg_pages);
        listen = sit ? 8000 : hb_re_listen_ms(g_bg_pages);
        for (left = listen; left > 0; ) {
            int slice = left > 5000 ? 5000 : left;
            /* Any saved headset, not only the one that dropped: one taken
             * out of its case meanwhile connects and plays right away,
             * without the page (build 20 log: it was turned down busy or
             * left unanswered until the page sent a command). */
            if (listen_any_saved(hci, ini, &g_ready, &g_ready_psm, slice)) {
                note_event("Headset reconnected");
                return 1;
            }
            (void)woke_up();                  /* our own wait is not a wake */
            if (hb_stop_requested() || cmd_waiting()) break;
            left -= slice;
            if (sit) break;
        }
        if (hb_stop_requested()) return 0;
        if (cmd_waiting()) continue;          /* a pick: checked at the top */
        if (sit) continue;
        g_bg_pages++;
        log_line("rejoin: gentle page %d of %d", g_bg_pages, HB_RE_PAGES);
        if (!hb_re_paging(g_bg_pages))
            log_line("rejoin: last page, after it only listening (radio left to the console)");
        g_user_connect = 0;
        g_bg_page = 1;
        btlink_page_scan_hold(hci, 0);
        j = try_saved(hci, ini, &g_ready, &g_ready_psm, HB_PAGE_MS);
        g_bg_page = 0;
        (void)woke_up();                      /* the page blocked up to 5 s */
        if (!j && !hb_stop_requested() && !transport_dead(hci)) {
            btlink_page_scan_hold(hci, 1);
        }
        if (j) {
            note_event("Headset reconnected");
            return 1;
        }
    }
}

/* Listen window: a saved headset that was turned off or put in its case calls
 * the console when it comes out. The normal idle keeps 4 reads armed, so the
 * console's own stack often answers first. While a browser has the page open
 * we arm all event reads for a short while (listening only, no page, no scan,
 * no adapter open or close), once per idle period, never while held, paused,
 * killed by the file, or a command waits. Then back to the 4 standing reads. */
static void lw_end(const char *why)
{
    if (g_lw_until > 0) {
        log_line("listen window: closed (%s)", why);
        g_lw_last_end = now_ms();
    }
    g_lw_until = 0;
    hci_usb_hint(g_stream_up, g_have_target, g_rejoining);
}

static void lw_tick(const headset_ini *ini)
{
    long now = now_ms();
    long seen;
    int open, blocked, paused;
    CTL_LOCK(&g_ctl);
    seen = g_ctl.page_seen_ms;
    paused = g_ctl.paused;
    CTL_UNLOCK(&g_ctl);
    open = seen && now - seen < HB_LW_SEEN_MS;
    blocked = !ini->ok || !ini->have_addr || paused || held(ini->addr) || cmd_waiting() ||
              access(AUTO_OFF_FILE, F_OK) == 0;
    if (g_lw_until > 0) {
        if (!open) lw_end("page closed");
        else if (blocked) lw_end("blocked");
        else if (now >= g_lw_until) { lw_end("time is up"); g_lw_used = 1; }
        return;
    }
    if (!open) { g_lw_used = 0; return; }        /* a reopened page may start a new one */
    if (g_lw_used || blocked) return;
    if (g_lw_last_end && now - g_lw_last_end < HB_LW_REARM_MS) return;
    g_lw_until = now + HB_LW_MS;
    log_line("listen window: all reads armed for %d s, no paging (page is open)", HB_LW_MS / 1000);
    hci_usb_hint(g_stream_up, g_have_target, 1);
}

/* Remember which controller is in use (shown on the control page). */
/* Fill Settings with one chip-labeled button per real BT adapter. */
static void refresh_adapter_picks(void)
{
    struct hci_usb_adapter list[HB_BT_NODES_MAX];
    int n, i, outn = 0;

    n = hci_usb_list_adapters(list, HB_BT_NODES_MAX);
    CTL_LOCK(&g_ctl);
    outn = 0;
    for (i = 0; i < n && outn < HB_BT_NODES_MAX; i++) {
        const char *p = list[i].path;
        if (!strncmp(p, "/dev/", 5)) p += 5;
        snprintf(g_ctl.bt_nodes[outn], sizeof g_ctl.bt_nodes[0], "%s", p);
        snprintf(g_ctl.bt_adapters[outn].node, sizeof g_ctl.bt_adapters[0].node, "%s", p);
        snprintf(g_ctl.bt_adapters[outn].label, sizeof g_ctl.bt_adapters[0].label, "%s", list[i].label);
        g_ctl.bt_adapters[outn].vid = list[i].vid;
        g_ctl.bt_adapters[outn].pid = list[i].pid;
        g_ctl.bt_adapters[outn].internal = list[i].internal;
        outn++;
    }
    g_ctl.bt_nodes_n = outn;
    g_ctl.bt_adapters_n = outn;
    CTL_UNLOCK(&g_ctl);
}

/* USB headphones (Sony dock / headset, ESP32 sink). Scanned here, off the
 * page's 1 s status poll: the scan opens every ugen node and uses ep0, the
 * pipe HCI commands go over. Published under the lock; logged on change
 * (or always with force). */
static void usb_audio_refresh(int force)
{
    int sony = 0, esp = 0, changed;
    char sn[48] = "", en[48] = "";
    hci_usb_audio_scan(&sony, sn, (int)sizeof sn, &esp, en, (int)sizeof en);
    if (!sony) sn[0] = 0;
    if (!esp) en[0] = 0;
    CTL_LOCK(&g_ctl);
    changed = g_ctl.usb_sony != sony || g_ctl.usb_esp != esp ||
              strcmp(g_ctl.usb_sony_name, sn) || strcmp(g_ctl.usb_esp_name, en);
    g_ctl.usb_sony = sony;
    g_ctl.usb_esp = esp;
    g_ctl.usb_audio = sony || esp;
    snprintf(g_ctl.usb_sony_name, sizeof g_ctl.usb_sony_name, "%s", sn);
    snprintf(g_ctl.usb_esp_name, sizeof g_ctl.usb_esp_name, "%s", en);
    snprintf(g_ctl.usb_audio_name, sizeof g_ctl.usb_audio_name, "%s",
             sony && sn[0] ? sn : esp && en[0] ? en : "");
    CTL_UNLOCK(&g_ctl);
    if (changed || force) {
        if (sony || esp)
            log_line("usb-audio: sony=%d (%s) esp=%d (%s)", sony, sn[0] ? sn : "-", esp, en[0] ? en : "-");
        else
            log_line("usb-audio: none");
    }
}

static void note_adapter(void)
{
    int i, vid = -1, pid = -1, na;
    char pref[sizeof g_ctl.bt_pref];
    __typeof__(g_ctl.bt_adapters[0]) ads[HB_BT_NODES_MAX];
    refresh_adapter_picks();
    CTL_LOCK(&g_ctl);
    g_ctl.bt_external = hci_usb_is_external();
    snprintf(g_ctl.bt_node, sizeof g_ctl.bt_node, "%s", hci_usb_node());
    hb_adapter_pref_word(g_ctl.bt_pref, (int)sizeof g_ctl.bt_pref);
    if (hci_usb_chip(&vid, &pid)) {
        g_ctl.chip_vid = vid;
        g_ctl.chip_pid = pid;
    } else {
        g_ctl.chip_vid = -1;
        g_ctl.chip_pid = -1;
    }
    /* Copies for the log: the page thread can change bt_pref and the
     * adapter list once the lock is released. */
    snprintf(pref, sizeof pref, "%s", g_ctl.bt_pref);
    na = g_ctl.bt_adapters_n;
    if (na > HB_BT_NODES_MAX) na = HB_BT_NODES_MAX;
    memcpy(ads, g_ctl.bt_adapters, sizeof ads[0] * (size_t)na);
    CTL_UNLOCK(&g_ctl);
    usb_audio_refresh(1);
    log_line("adapter: using %s (%s), pref=%s, %d Bluetooth adapter(s) listed", hci_usb_node(),
             hci_usb_is_external() ? "USB adapter, the console chip is untouched" : "the console's own chip",
             pref, na);
    for (i = 0; i < na; i++)
        log_line("adapter: pick %s = %s (%04x:%04x)%s",
                 ads[i].node, ads[i].label, ads[i].vid & 0xffff, ads[i].pid & 0xffff,
                 ads[i].internal ? " [console]" : "");
}

/* Rest mode resets the Bluetooth USB device: close everything and open it
 * again (quick tries first, then every 5 s) until it is back or Stop. */
static int reopen_bt(hci_t *hci, a2dp_session **asess, a2dp_open_opts *opts, headset_ini *ini)
{
    int attempt = 0;
    char why[160];
    note_event("Bluetooth adapter reset, starting it again");
    write_status("reconnecting");
    ctl_set_state("reconnecting", NULL);
    if (*asess) a2dp_close(*asess);
    *asess = NULL;
    if (hci->ops && hci->ops->cmd && hci_usb_is_external()) {
        /* A USB dongle we leave stays powered with page scan on and no host
         * behind it: a headset calling its last device would reach it and
         * wait for an answer that never comes, while the new adapter pages
         * it. Scans off first (our own ACL is already closed). The console
         * chip is the system's and is never touched. Fails harmlessly if
         * the dongle is already gone. */
        unsigned char off = 0;
        if (hci->ops->cmd(hci->ctx, HB_OP_WRITE_SCAN_ENABLE, &off, 1))
            log_line("reopen: page/inquiry scan off on the old adapter %s", hci_usb_node());
    }
    if (hci->ops && hci->ops->close) hci->ops->close(hci->ctx);
    memset(hci, 0, sizeof *hci);
    {
        /* Left a live stream for another adapter: give the headset time to
         * see the old link is gone before the new adapter pages it (an
         * immediate page from a second dongle hit page timeout). */
        int settle = hb_switch_settle_ms(g_ad_switch_live, g_ad_close_ok);
        g_ad_switch_live = g_ad_close_ok = 0;
        if (settle > 0) {
            log_line("reopen: waiting %d ms before the new adapter pages the headset", settle);
            while (settle > 0 && !hb_stop_requested()) {
                usleep(250 * 1000);
                settle -= 250;
            }
        }
    }
    /* Status must not keep showing the previous chip (often the console)
     * while we hunt for the USB stick after Settings → Console → USB. */
    CTL_LOCK(&g_ctl);
    g_ctl.chip_vid = -1;
    g_ctl.chip_pid = -1;
    g_ctl.chip_family = 0;
    g_ctl.bt_node[0] = 0;
    hb_adapter_pref_word(g_ctl.bt_pref, (int)sizeof g_ctl.bt_pref);
    CTL_UNLOCK(&g_ctl);
    while (!hb_stop_requested()) {
        int left, ad = 0;
        CTL_LOCK(&g_ctl);
        ad = g_ctl.req_adapter;
        if (ad) {
            /* A later Settings pick (USB → Auto, etc.): drop the old reopen
             * request's leftover and start again with the new preference. */
            g_ctl.req_adapter = 0;
            hb_adapter_pref_word(g_ctl.bt_pref, (int)sizeof g_ctl.bt_pref);
        }
        CTL_UNLOCK(&g_ctl);
        if (ad) {
            char pref[sizeof g_ctl.bt_pref];
            CTL_LOCK(&g_ctl);
            snprintf(pref, sizeof pref, "%s", g_ctl.bt_pref);
            CTL_UNLOCK(&g_ctl);
            log_line("reopen: adapter preference changed to %s, trying that", pref);
            attempt = 0;
        }
        left = hb_reopen_delay_ms(attempt++);
        while (left > 0 && !hb_stop_requested()) {
            CTL_LOCK(&g_ctl);
            ad = g_ctl.req_adapter;
            CTL_UNLOCK(&g_ctl);
            if (ad) break;               /* pick up the new choice without waiting out the delay */
            usleep(250 * 1000);
            left -= 250;
        }
        if (hb_stop_requested()) break;
        if (ad) continue;
        if (!hci_usb_open(hci)) {
            char want[32], node[32];
            int sel;
            if (attempt == 1 || attempt % 12 == 0) {
                char pref[sizeof g_ctl.bt_pref];
                CTL_LOCK(&g_ctl);
                snprintf(pref, sizeof pref, "%s", g_ctl.bt_pref);
                CTL_UNLOCK(&g_ctl);
                log_line("reopen: controller not back yet (try %d, pref=%s)", attempt, pref);
                refresh_adapter_picks();
            }
            /* Explicit ugen that is not a Bluetooth adapter (e.g. a hub): say so. */
            sel = hb_adapter_selection(node, (int)sizeof node);
            if (sel == HB_SEL_NODE && attempt == 1) {
                const char *p = node;
                if (!strncmp(p, "/dev/", 5)) p += 5;
                snprintf(want, sizeof want, "%s", p);
                note_event("That USB device is not a Bluetooth adapter. Pick Auto or another adapter.");
                log_line("reopen: %s did not open as a Bluetooth controller", want);
            }
            continue;
        }
        note_adapter();
        {
            int fam = 0;
            if (!bt_adapter_bringup(*hci, hci_usb_is_external(), &fam, why, (int)sizeof why)) {
                log_line("reopen: adapter setup failed: %s", why[0] ? why : "unknown");
                if (hci->ops && hci->ops->close) hci->ops->close(hci->ctx);
                memset(hci, 0, sizeof *hci);
                continue;
            }
            CTL_LOCK(&g_ctl);
            g_ctl.chip_family = fam;
            CTL_UNLOCK(&g_ctl);
        }
        if (ini->have_addr) memcpy(opts->prefer_addr, ini->addr, 6);
        *asess = a2dp_open(*hci, opts);
        if (*asess) {
            if (!hci_usb_is_external())
                hb_host_bdaddr_learn_console(*hci);
            log_line("bt: back after %d tries", attempt);
        note_event("Bluetooth is back");
            (void)diag_save();
            return 1;
        }
        log_line("reopen: controller setup failed (try %d)", attempt);
        if (hci->ops && hci->ops->close) hci->ops->close(hci->ctx);
        memset(hci, 0, sizeof *hci);
    }
    return 0;
}

int main(void)
{
    hci_t hci;
    a2dp_session *asess = NULL;
    a2dp_open_opts opts;
    headset_ini ini;
    int rc = 2, mk_errno = 0, lock_rc, lock_errno = 0, log_ok;
    char prev_tail[360] = "";
    char why[160] = "";

    /* First sign of life, before any file, lock or library work: if this
     * toast shows but nothing else happens, the payload did start and the
     * log/diag.txt say where it stopped; if it does not show, the loader
     * never ran it. */
    hb_set_proc_name(HB_PROC_NAME);   /* "hearbridge.elf" in process lists, not payload.elf (#24) */
    notify("HearBridge %s: starting", HEARBRIDGE_VERSION);

    if (mkdir(STATE_DIR, 0755) != 0 && errno != EEXIST) mk_errno = errno;
    unlink(DEVICES_JSON);      /* a list from an older run or build is stale */

    /* Log first so a lock problem is written down too (a second instance
     * only appends a few lines before it exits). */
    {
        /* How did the previous run end? Its last log lines (kept in the append-only
         * log) go into /api/diag, so a payload that died on its own (e.g. when the
         * network dropped) can be diagnosed from the page without FTP. */
        char t[360];
        int got = log_file_tail(LOG_PATH, t, (int)sizeof t), k;   /* the end only, not the whole file */
        if (got > 0) {
            for (k = 0; k < got; k++) if (t[k] == '\n' || t[k] == '\r') t[k] = '|';
            snprintf(prev_tail, sizeof prev_tail, "%s", t);
        }
    }
    log_ok = log_open(LOG_PATH);
    /* Bundle Realtek USB firmware onto the console so a UB600 / RTL8761BU
     * needs no manual copy under /data/hearbridge/firmware/. */
    hb_rtl_ensure_firmware();
    diag_init(NULL);           /* file path set once we own the lock */
    diag_set("hearbridge", "%s (one build for all firmwares, compiled %s)", HEARBRIDGE_VERSION,
             __DATE__);
    if (prev_tail[0]) diag_set("previous run ended with", "%s", prev_tail);
    /* A newly sent ELF always wins, whatever version is running (same
     * one included): the old instance is asked to stop (stop file +
     * SIGTERM; it closes the headset, the page and the Bluetooth device),
     * killed if it has not stopped after a few seconds, and this one starts. */
    {
        long old_pid = 0;
        lock_rc = lock_take_over(LOCK_PATH, HB_STOP_PATH, 8000, 3000, &lock_errno, &old_pid);
        if (old_pid && lock_rc != LOCK_BUSY) {
            if (!hb_wait_pid_gone(old_pid, 5000))
                log_line("takeover: pid %ld still listed 5 s after it let go of the lock", old_pid);
        }
        /* Always clear any leftover copy by name and page port — a stale
         * lock file or a copy blocked in USB must not leave the page port on an
         * older version after a fresh send. */
        hb_force_replace(HB_STOP_PATH, LOCK_PATH);
        if (lock_rc == LOCK_BUSY || lock_rc == LOCK_OK) {
            lock_release();
            lock_rc = lock_take_ex(LOCK_PATH, &lock_errno);
        }
        if (old_pid && lock_rc != LOCK_BUSY) {
            if (old_pid > 0)
                log_line("HearBridge PS5 %s: replaced the running instance (pid %ld)", HEARBRIDGE_VERSION, old_pid);
            else
                log_line("HearBridge PS5 %s: replaced the running instance (found by its page port)", HEARBRIDGE_VERSION);
            notify("HearBridge %s: replaced the running copy", HEARBRIDGE_VERSION);
            usleep(500 * 1000);
        } else if (lock_rc != LOCK_BUSY) {
            /* force_replace may have cleared a nameless / port-only copy. */
            log_line("HearBridge PS5 %s: startup after replace sweep", HEARBRIDGE_VERSION);
        }
    }
    if (lock_rc == LOCK_BUSY) {
        log_line("HearBridge PS5 %s: the running instance would not stop; refreshing the home-screen icon only",
                 HEARBRIDGE_VERSION);
        home_tile(1);
        notify("HearBridge: already running and could not be stopped. Use Stop on the page, then run it again.");
        log_close();
        return 1;
    }
    diag_set_path(DIAG_PATH);
    if (lock_rc == LOCK_NO_WRITE) {
        /* Not "already running": the state folder is not writable. Carry on
         * so the page and /api/diag still work. */
        notify("HearBridge: cannot write %s (errno %d). Continuing; settings and logs may not be saved.",
               STATE_DIR, lock_errno);
    }

    hb_stop_init();
    log_line("HearBridge PS5 %s", HEARBRIDGE_VERSION);
    diag_set("state dir", "%s: mkdir errno %d; lock %s (errno %d); log %s", STATE_DIR, mk_errno,
             lock_rc == LOCK_OK ? "ok" : "NOT WRITABLE", lock_errno, log_ok ? "ok" : "NOT WRITABLE");
    (void)diag_save();
    log_line("attach to running controller (no reset); stop file %s", HB_STOP_PATH);
    if (file_exists(HCI_DEBUG_PATH)) {
        /* "lan" in the file: the debug endpoints also answer other machines. */
        char w[8] = "";
        FILE *df = fopen(HCI_DEBUG_PATH, "r");
        if (df) { if (!fgets(w, (int)sizeof w, df)) w[0] = 0; fclose(df); }
        hcidbg_enable();
        http_hci_allow_lan(!strncmp(w, "lan", 3));
        log_line("debug: %s present: HCI trace at /api/hcilog, raw commands at /api/hci (%s)", HCI_DEBUG_PATH,
                 !strncmp(w, "lan", 3) ? "console and LAN" : "console only; write lan in the file for the LAN");
    }
    {
        char ct[32] = "";
        FILE *cf = fopen(CHIP_PATH, "r");
        if (cf) {
            if (!fgets(ct, (int)sizeof ct, cf)) ct[0] = 0;
            fclose(cf);
            btchip_set_override(btchip_parse_override(ct));
            log_line("chip: %s says \"%.20s\" -> %s", CHIP_PATH, ct,
                     btchip_get_override() >= 0 ? btchip_profile_name(btchip_get_override()) : "ignored (use mediatek or marvell)");
        }
    }
    ctl_init(&g_ctl, HEARBRIDGE_VERSION);
    snprintf(g_ctl.devices_path, sizeof g_ctl.devices_path, "%s", DEVICES_JSON);
    snprintf(g_ctl.select_path, sizeof g_ctl.select_path, "%s", SELECT_TXT);
    snprintf(g_ctl.saved_path, sizeof g_ctl.saved_path, "%s", SAVED_JSON);
    g_ctl.gain_pct = read_gain_pct();
    g_ctl.key_vol = read_key_vol();
    g_ctl.auto_connect = read_auto_connect();
    log_line("startup: auto-reconnect on USB adapter %s (%s)", g_ctl.auto_connect ? "on" : "off", AUTOCONN_PATH);
    log_line("volume: base gain %d%% (%s)", g_ctl.gain_pct, GAIN_PATH);
    /* The old global mode file is the default for headsets without
     * their own setting yet. */
    g_ctl.latency_ms = HB_LAT_DEFAULT_MS;
    log_line("latency: default target %d ms for a new headset", g_ctl.latency_ms);
    {
        char url[64];
        int port;
        a2dp_inquiry_abort = cmd_waiting;
        a2dp_inquiry_progress = inquiry_progress;
        btlink_abort_connect = btlink_forget_abort;
        btlink_press_is_for = press_is_for;
        btlink_saved_peer = saved_peer;
        hci_usb_conn_req_hook = conn_req_hook;
        btlink_on_acl_up = on_acl_up;
        port = http_start(&g_ctl, url, (int)sizeof url);
        if (port) {
            CTL_LOCK(&g_ctl);
            snprintf(g_ctl.url, sizeof g_ctl.url, "%s", url);
            CTL_UNLOCK(&g_ctl);
            log_line("http: control page at %s", url);
            diag_set("web page", "%s (diagnostics at %s/api/diag)", url, url);
            notify("HearBridge %s: %s", HEARBRIDGE_VERSION, url);
        } else {
            log_line("http: control page could not start");
            diag_set("web page", "FAILED to start (ports %d-%d)", http_base_port(), http_base_port() + HB_HTTP_PORTS - 1);
            notify("hearbridge: started\n%s", HEARBRIDGE_VERSION);
        }
    }

    /* Home-screen tile that opens the control page in the browser. */
    home_tile(0);

    games_load();
    CTL_LOCK(&g_ctl);
    games_publish_locked();
    CTL_UNLOCK(&g_ctl);

    /* Diagnostics: firmware, audio libraries and every USB device
     * (read-only). They run only after the page and the icon are up, so
     * everything before this point is the 1.0.2 startup path. */
    sysinfo_collect();
    (void)avcap2_probe();
    (void)hci_usb_survey();
    refresh_adapter_picks();
    /* Game detection and the rest mode watch look their system calls up
     * here, one after the other: the kernel_dynlib_* helpers are not safe
     * to run from several threads at once (fw 10.20 lost lookups when the
     * game thread raced avcap2_probe). The threads start after that. */
    (void)hb_game_sys_avail();
    (void)hb_rest_sys_avail();
    g_game_thr_up = pthread_create(&g_game_thr, NULL, game_thread, NULL) == 0;
    g_rest_thr_up = pthread_create(&g_rest_thr, NULL, rest_thread, NULL) == 0;
    g_usb_thr_up = pthread_create(&g_usb_thr, NULL, usb_thread, NULL) == 0;
    (void)diag_save();

    if (!headset_ini_load(&ini) && !ini.have_addr)
        log_line("select: no headset.ini — will discover a new device");
    g_npaired = paired_load(PAIRED_INI, g_paired, PAIRED_MAX);
    if (ini.ok && paired_find(g_paired, g_npaired, ini.addr) < 0) {
        g_paired[g_npaired < PAIRED_MAX ? g_npaired++ : PAIRED_MAX - 1] = ini;
        paired_save(PAIRED_INI, g_paired, g_npaired);
    }
    if (!ini.ok && g_npaired) use_saved(0, &ini);
    log_line("saved: %d paired device(s)%s", g_npaired, ini.ok ? ", reconnecting the current one first" : "");
    publish_saved(&ini);

    memset(&hci, 0, sizeof hci);
    if (!hci_usb_open(&hci)) {
        log_line("hearbridge: HCI open failed");
        (void)diag_save();
        notify("HearBridge: HCI open failed");
        bt_failed_wait("error hci-open-failed");
        goto out;
    }
    note_adapter();
    {
        int fam = 0;
        if (!bt_adapter_bringup(hci, hci_usb_is_external(), &fam, why, (int)sizeof why)) {
            log_line("hearbridge: Bluetooth adapter setup failed: %s", why[0] ? why : "unknown");
            diag_set("bt adapter", "%s", why[0] ? why : "setup failed");
            (void)diag_save();
            notify("HearBridge: adapter setup failed\n%s", why[0] ? why : "see /api/diag");
            bt_failed_wait("error adapter-setup-failed");
            goto close_hci;
        }
        CTL_LOCK(&g_ctl);
        g_ctl.chip_family = fam;
        CTL_UNLOCK(&g_ctl);
    }
    {
        int vid, pid;
        if (hci_usb_chip(&vid, &pid)) {
            CTL_LOCK(&g_ctl);
            g_ctl.chip_vid = vid;
            g_ctl.chip_pid = pid;
            CTL_UNLOCK(&g_ctl);
        }
        (void)diag_save();
    }

    memset(&opts, 0, sizeof opts);
    opts.inquiry_seconds = 3;
    if (ini.have_addr) memcpy(opts.prefer_addr, ini.addr, 6);
    asess = a2dp_open(hci, &opts);
    if (!asess) {
        log_line("hearbridge: controller setup failed");
        diag_set("bt setup", "FAILED (a2dp_open)");
        (void)diag_save();
        notify("HearBridge: controller setup failed");
        bt_failed_wait("error controller-setup-failed");
        goto close_hci;
    }
    if (!hci_usb_is_external())
        hb_host_bdaddr_learn_console(hci);
    hci_scan_check(hci);   /* page scan left off by a copy that died mid-pause */
    if (hb_startup_autoconnect(g_ctl.auto_connect && access(AUTO_OFF_FILE, F_OK) != 0,
                               hci_usb_is_external(), ini.ok && !hb_block_has(ini.addr))) {
        memset(&g_pending, 0, sizeof g_pending);
        g_pending.kind = CMD_AUTO_RECONNECT;
        log_line("startup: auto-reconnect queued for \"%s\" (USB adapter)",
                 ini.name[0] ? ini.name : "-");
    } else if (ini.ok) {
        log_line("startup: auto-reconnect skipped (%s)",
                 !g_ctl.auto_connect || access(AUTO_OFF_FILE, F_OK) == 0 ? "disabled" :
                 !hci_usb_is_external() ? "console chip in use" : "device blocked");
    }

    /* Stream until stopped; reconnect after a drop or failure. The web
     * page can pause (Disconnect) and resume (Connect). */
    for (;;) {
        int r, paused, want_ad = 0, from_rest = 0;
        if (g_rest_down) {
            if (asess) { a2dp_close(asess); asess = NULL; }
            if (hci.ops && hci.ops->close) hci.ops->close(hci.ctx);
            memset(&hci, 0, sizeof hci);
            log_line("rest: Bluetooth controller closed, waiting for wake");
            while (g_rest_down && !hb_stop_requested()) usleep(250 * 1000);
            if (hb_stop_requested()) { rc = 0; break; }
            from_rest = 1;
        }
        CTL_LOCK(&g_ctl);
        want_ad = g_ctl.req_adapter;
        if (want_ad) g_ctl.req_adapter = 0;
        CTL_UNLOCK(&g_ctl);
        if (want_ad || from_rest || !hci.ops || transport_dead(hci)) {
            int ac_on;
            CTL_LOCK(&g_ctl);
            paused = g_ctl.paused;
            ac_on = g_ctl.auto_connect;
            CTL_UNLOCK(&g_ctl);
            if (want_ad) note_event("Switching Bluetooth adapter");
            if (!reopen_bt(&hci, &asess, &opts, &ini)) { rc = 0; break; }
            (void)headset_ini_load(&ini);
            g_rest_resume = g_rest_wake = 0;   /* the reconnect below covers it */
            if (ini.ok && !paused && !held(ini.addr)) {
                /* Rest mode or a Settings adapter change: the headset we were
                 * using, right away. (Adapter switch used to skip this, so the
                 * page left the headset disconnected after reopen.) */
                memset(&g_pending, 0, sizeof g_pending);
                if (!want_ad &&
                    hb_startup_autoconnect(ac_on && access(AUTO_OFF_FILE, F_OK) != 0,
                                           hci_usb_is_external(), !hb_block_has(ini.addr))) {
                    g_pending.kind = CMD_AUTO_RECONNECT;
                    g_bg_pages = 0;
                } else {
                    g_pending.kind = CMD_RECONNECT;
                    if (want_ad) g_user_connect = 1;
                }
            }
        }
        r = run_session(asess, hci, &ini);
        persist_gain_if_dirty();
        if (r == RUN_STOP) { rc = 0; break; }
        if (r == RUN_SWITCH || r == RUN_FORGOT) continue;   /* g_pending: the next step */
        {
            /* Adapter change mid-stream returns RUN_AWAY with req_adapter set:
             * reopen + reconnect at the top, do not sit in idle first. */
            int ad = 0;
            CTL_LOCK(&g_ctl);
            ad = g_ctl.req_adapter;
            CTL_UNLOCK(&g_ctl);
            if (ad || g_rest_down) continue;
        }
        CTL_LOCK(&g_ctl);
        paused = g_ctl.paused;
        g_ctl.req_connect = 0;
        CTL_UNLOCK(&g_ctl);
        /* A Disconnect on the page stays idle. A drop does not page hard:
         * listen, a few short pages, then sit until the headset connects in. */
        if ((r == RUN_PAUSED || paused) && ini.ok && !g_rest_resume) hold_add(ini.addr, 1);
        if (r == RUN_DROPPED) {
            g_want_until = 0;
            notify("HearBridge: connection lost\n%s",
                   ini.ok && ini.name[0] ? ini.name : "headphones");
        }
        if (r == RUN_AWAY) {
            g_want_until = 0;
            notify("HearBridge: disconnected\n%s",
                   ini.ok && ini.name[0] ? ini.name : "headphones");
            if (ini.ok) case_settle_begin(ini.addr);
        }
        /* Case / power-off (RUN_AWAY): stay disconnected and listen.
         * Don't page a headset that just went away. */
        if (r == RUN_DROPPED && !paused && ini.ok && !held(ini.addr)) {
            int j = gentle_rejoin(hci, &ini);
            if (j == 1) continue;
            if (hb_stop_requested()) { rc = 0; break; }
            if (j == 2) {
                (void)headset_ini_load(&ini);
                continue;
            }
        }
        publish_saved(NULL);
        if (r == RUN_PAUSED || paused || r == RUN_DROPPED || r == RUN_AWAY || !g_ctl.detail[0] ||
            strncmp(g_ctl.detail, "error", 5)) {
            write_status("disconnected");
            ctl_set_state("disconnected", NULL);
        } else {
            ctl_set_state("error", NULL);     /* keep the error label (e.g. page-timeout) */
        }
        CTL_LOCK(&g_ctl);
        g_ctl.device[0] = 0;
        CTL_UNLOCK(&g_ctl);
        log_line("hearbridge: idle — waiting for Connect");
        if (g_npaired || ini.ok) btlink_page_scan_hold(hci, 1);   /* once for the idle period */
        {
            /* Auto-connect: headsets that page us on power-on are accepted
             * (listen below). For ones that only wait to be paged: one short
             * page of the most recent saved headset every 12 s, for 10 min,
             * never after a manual Disconnect or a case close (it pages us
             * itself when it comes out), never while a page command waits. */
            long idle_t0 = now_ms(), next_auto = now_ms() + hb_auto_gap_ms(g_bg_pages), window = 600000;
            /* Case close: no page during settle (bounce). After settle, page
             * again so buds taken out of the case are found (XM often waits). */
            int auto_ok = r != RUN_AWAY;
            int from_auto = (r == RUN_AUTO_IDLE);
            int away_armed = (r == RUN_AWAY);
            long away_page_until = 0;
            long last_page_seen = 0;
            int ap_cursor = 0;            /* round robin over the saved list, newest first */
            long slow_next = 0;           /* after the first pages: one a minute (USB adapter) */
            int slow_logged = 0;
            if (away_armed && ini.ok) {
                next_auto = g_case_until > 0 ? g_case_until + 200 : now_ms() + 2700;
                away_page_until = now_ms() + 180000; /* keep looking for 3 min after case */
            }
            if (g_bg_pages && !hb_auto_page_ok(g_bg_pages))
                log_line("auto: background pages used up (%d), only listening until Connect or a wake", g_bg_pages);
            (void)woke_up();
            g_lw_used = 0;
            for (;;) {
                int go;
                if (hb_stop_requested()) break;
                if (g_rest_down) break;                  /* release USB before suspend */
                if (transport_dead(hci)) break;          /* reopened at the top */
                if (away_armed && !auto_ok) {
                    if (!g_case_on || now_ms() >= g_case_until) {
                        case_settle_clear();
                        auto_ok = 1;
                        away_armed = 0;
                        g_bg_pages = 0;
                        next_auto = now_ms() + 200;
                        away_page_until = now_ms() + 180000;
                        log_line("case: settle done, paging for headset out of case");
                        note_event("Looking for headset");
                        set_why("");
                    }
                }
                /* Opening the HearBridge page after a case close: page now
                 * (listen-window used to arm reads with no paging). */
                {
                    long seen;
                    CTL_LOCK(&g_ctl);
                    seen = g_ctl.page_seen_ms;
                    CTL_UNLOCK(&g_ctl);
                    if (seen && seen != last_page_seen) {
                        long gap = last_page_seen ? (seen - last_page_seen) : HB_LW_SEEN_MS;
                        last_page_seen = seen;
                        if (away_page_until && now_ms() < away_page_until && ini.ok && !paused &&
                            gap >= HB_LW_SEEN_MS && now_ms() - seen < HB_LW_SEEN_MS) {
                            next_auto = now_ms();
                            if (g_bg_pages > 0) g_bg_pages--; /* don't burn the budget on a kick */
                            if (!hb_auto_page_ok(g_bg_pages)) g_bg_pages = 0;
                            log_line("case: page reopened, kick page for headset");
                        }
                    }
                }
                {
                    int ad = 0;
                    CTL_LOCK(&g_ctl);
                    ad = g_ctl.req_adapter;
                    CTL_UNLOCK(&g_ctl);
                    if (ad) break;                       /* reopen at the top */
                }
                if (g_rest_resume && (g_rest_wake || woke_up())) {
                    /* We stopped it for rest mode: the same headset, now. */
                    g_rest_resume = g_rest_wake = 0;
                    note_event("Console woke up, reconnecting the headset");
                    if (ini.ok) {
                        int ac_on;
                        CTL_LOCK(&g_ctl);
                        ac_on = g_ctl.auto_connect;
                        CTL_UNLOCK(&g_ctl);
                        memset(&g_pending, 0, sizeof g_pending);
                        if (hb_startup_autoconnect(ac_on && access(AUTO_OFF_FILE, F_OK) != 0,
                                                   hci_usb_is_external(), !hb_block_has(ini.addr))) {
                            g_pending.kind = CMD_AUTO_RECONNECT;
                            g_user_connect = 0;
                            g_bg_pages = 0;
                        } else {
                            g_pending.kind = CMD_RECONNECT;
                            g_user_connect = 1;
                        }
                        break;
                    }
                }
                if (woke_up()) {
                    /* Rest mode ended: a fresh window of background pages,
                     * even after a case close (the headset may be on now). */
                    note_event("Console woke up, looking for the headset");
                    idle_t0 = now_ms();
                    window = HB_RESUME_PAGE_WINDOW_MS;
                    next_auto = now_ms() + 1500;
                    auto_ok = 1;
                    g_bg_pages = 0;
                }
                bg_tick(&ini);
                lw_tick(&ini);
                CTL_LOCK(&g_ctl);
                go = g_ctl.req_connect;
                g_ctl.req_connect = 0;
                g_ctl.req_disconnect = 0;     /* nothing up to disconnect: never carried into the next stream */
                if (go) g_ctl.paused = 0;
                CTL_UNLOCK(&g_ctl);
                if (go && !g_pending.kind) {
                    (void)poll_cmd(&g_pending, &ini);   /* a pick from the page wins */
                    if (!g_pending.kind) g_nhold = 0;   /* plain Connect: the current one again */
                }
                if (!go && poll_cmd(&g_pending, &ini)) go = 1;
                if (go) {
                    CTL_LOCK(&g_ctl);
                    g_ctl.paused = 0;
                    CTL_UNLOCK(&g_ctl);
                    g_user_connect = 1;
                    if (g_pending.kind != CMD_SCAN) g_bg_pages = 0;
                    break;
                }
                {
                    int reset = 0;
                    CTL_LOCK(&g_ctl);
                    reset = g_ctl.req_reset;
                    if (reset) g_ctl.req_reset = 0;
                    CTL_UNLOCK(&g_ctl);
                    if (reset && ini.ok) {
                        unsigned h = acl_track_handle(ini.addr);
                        btlink *rl = btlink_create(hci, 1021, 7);
                        if (hci.ops && hci.ops->cmd)
                            hci.ops->cmd(hci.ctx, 0x0402, NULL, 0); /* our inquiry */
                        if (rl) {
                            if (hci.ops && hci.ops->cmd)
                                hci.ops->cmd(hci.ctx, 0x0408, ini.addr, 6); /* our page */
                            if (h) btlink_drop_handle(rl, h, 800); /* this headset only */
                            btlink_destroy(rl);
                        }
                        note_event("Connection reset");
                        log_line("link: reset our page and our headset ACL only");
                    }
                }
                persist_gain_if_dirty();
                if (g_npaired || ini.ok) {
                    btlink *back = NULL;
                    unsigned bpsm = 0;
                    if (answer_saved_calls(hci, &ini, &back, &bpsm) ||
                        listen_any_saved(hci, &ini, &back, &bpsm, 400)) {
                        g_ready = back;
                        g_ready_psm = bpsm;
                        break;
                    }
                } else {
                    idle_pump(hci, 100);
                }
                int ac_on;
                CTL_LOCK(&g_ctl);
                paused = g_ctl.paused;
                ac_on = g_ctl.auto_connect;
                CTL_UNLOCK(&g_ctl);
                int fast_ok = hb_auto_page_ok(g_bg_pages) && now_ms() - idle_t0 < window;
                int in_away = away_page_until && now_ms() < away_page_until;
                int slow_ok = !fast_ok && !in_away && g_npaired > 0 &&
                              hb_autopick_slow_ok(ac_on && access(AUTO_OFF_FILE, F_OK) != 0,
                                                  hci_usb_is_external(), paused);
                if (slow_ok && !slow_logged) {
                    slow_logged = 1;
                    if (!slow_next) slow_next = now_ms() + HB_AP_SLOW_MS;
                    log_line("auto: now one page a minute over the saved devices (USB adapter)");
                }
                if (auto_ok && !paused && (!from_auto || (ac_on && hci_usb_is_external())) &&
                    !cmd_waiting() &&
                    ((fast_ok && now_ms() >= next_auto) || (slow_ok && now_ms() >= slow_next))) {
                    btlink *back = NULL;
                    unsigned bpsm = 0;
                    int got, pos = 1, cnt = 1, ok;
                    headset_ini cand;
                    /* After a case close, still take turns over saved devices.
                     * Looking only for the one that went away left another
                     * headset, taken out of its case, waiting for a manual page. */
                    ok = autopick_saved(&ini, &ap_cursor, &cand, &pos, &cnt);
                    if (!ok) {
                        if (slow_ok) slow_next = now_ms() + HB_AP_SLOW_MS;
                        else next_auto = now_ms() + hb_auto_gap_ms(g_bg_pages);
                        continue;
                    }
                    log_line("auto: %s page of %s (%d/%d)", slow_ok ? "slow" : "background",
                             cand.name[0] ? cand.name : "a saved device", pos, cnt);
                    g_user_connect = 0;
                    btlink_page_scan_hold(hci, 0);
                    g_bg_page = 1;
                    got = try_saved(hci, &cand, &back, &bpsm, HB_BG_PAGE_MS);
                    g_bg_page = 0;
                    (void)woke_up();              /* the page blocked up to 5 s */
                    if (slow_ok)
                        slow_next = now_ms() + HB_AP_SLOW_MS;
                    else
                        g_bg_pages++;
                    if (!got && !slow_ok && !hb_auto_page_ok(g_bg_pages))
                        log_line("auto: %d background pages done, now only listening", g_bg_pages);
                    if (got) {
                        if (memcmp(cand.addr, ini.addr, 6) || !ini.ok) {
                            /* another saved device answered: it is the current one now */
                            ini = cand;
                            keep_identity(&ini);
                            if (!headset_ini_save(&ini)) log_line("saved: cannot write headset.ini");
                            publish_saved(&ini);
                        }
                        log_line("auto: connected %s", ini.name[0] ? ini.name : "a saved device");
                        case_settle_clear();
                        note_event("%s turned on, connecting", ini.name[0] ? ini.name : "Headset");
                        g_ready = back;
                        g_ready_psm = bpsm;
                        break;
                    }
                    if (hb_stop_requested() || transport_dead(hci)) break;
                    btlink_page_scan_hold(hci, 1);
                    set_why("");
                    write_status("disconnected");
                    ctl_set_state("disconnected", NULL);
                    if (away_page_until && now_ms() < away_page_until) {
                        /* Case reopen: page every ~3 s, reset budget if empty. */
                        if (!hb_auto_page_ok(g_bg_pages)) g_bg_pages = 0;
                        next_auto = now_ms() + 4500;
                    } else {
                        next_auto = now_ms() + hb_auto_gap_ms(g_bg_pages);   /* backoff after this attempt */
                    }
                }
            }
        }
        lw_end("leaving idle");
        if (!transport_dead(hci)) btlink_page_scan_hold(hci, 0);   /* put back once */
        if (hb_stop_requested()) { rc = 0; break; }
        (void)headset_ini_load(&ini);
        continue;
    }

    if (asess) a2dp_close(asess);
close_hci:
    if (hci.ops) {
        /* Leave the radio the way the system expects it (#29): no page or
         * inquiry of ours left running, our ACL closed, scans put back. */
        hci_scan_release(hci);
        btlink_release(hci);
    }
    if (hci.ops && hci.ops->close) hci.ops->close(hci.ctx);
out:
    if (g_game_thr_up) {
        g_game_quit = 1;
        pthread_join(g_game_thr, NULL);
    }
    if (g_rest_thr_up) {
        g_game_quit = 1;
        pthread_join(g_rest_thr, NULL);
    }
    if (g_usb_thr_up) {
        g_game_quit = 1;
        pthread_join(g_usb_thr, NULL);
    }
    http_stop();
    persist_gain_if_dirty();
    {
        int cc = btlink_last_close_confirmed();
        log_line("stop: own ACL close %s%s",
                 cc == 1 ? "confirmed (Disconnection Complete)" :
                 cc == 0 ? "sent, completion NOT seen" : "not needed (no link)",
                 btlink_own_acl_pending() ? "; WARNING: an own handle is still marked up" : "");
    }
    if (hb_stop_requested()) {
        write_status("stopped");
        log_line("stop: clean exit");
    }
    hb_stop_clear();
    log_close();
    lock_release();
    return rc;
}

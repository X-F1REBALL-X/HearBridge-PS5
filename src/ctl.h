/* Shared state between the streaming loop and the web control thread.
 * Developed by X-F1REBALL-X. */
#ifndef HEARBRIDGE_CTL_H
#define HEARBRIDGE_CTL_H

#include <pthread.h>

#define HB_GAIN_DEFAULT_PCT 250   /* software base gain, middle of the slider */
#define HB_GAIN_MAX_PCT     500

/* Per-run random token: the page carries it and sends it back in the
 * X-HB-Token header of every state-changing POST (see http.c). */
#define HB_TOKEN_LEN 32

typedef struct {
    pthread_mutex_t mu;
    /* controls (web → stream loop) */
    int gain_pct;          /* 0..500: software base gain */
    int gain_dirty;        /* persist gain_pct to the gain file */
    int muted;
    int tone;              /* web tone toggle (or the tone file) */
    int req_hs_volume;     /* 0..127 to send as SetAbsoluteVolume, -1 none */
    int req_connect, req_disconnect, req_stop, req_reset;
    int paused;            /* user pressed Disconnect: stay idle */
    int latency_ms;        /* media queue target, 60..1000 ms (per headset) */
    int codec_pref;        /* HB_CODEC_* picked on the page (per headset) */
    int prefs_dirty;       /* per-headset settings changed: save them */
    int codec_avail;       /* bit per HB_CODEC_* the current sink takes (0 = unknown) */
    int eq_on;             /* equalizer (per headset) */
    int eq_db[5];          /* -12..12 dB: 80 Hz shelf, 250, 1k, 3.5k, 10 kHz shelf */
    unsigned eq_seq;       /* bumped on every change (stream loop re-designs) */
    int night;             /* night mode compressor (per headset) */
    int night_db10;        /* its gain right now, tenths of a dB (status) */
    int batt_alert;        /* last low battery heads-up: 20 / 10, 0 none */
    unsigned batt_alert_seq; /* bumped with each one (the page toasts once) */
    int rest_watch;        /* 1 = rest mode requests can be seen */
    int usb_audio;         /* 1 = any USB Headphones plugged (Sony or ESP) */
    char usb_audio_name[48]; /* first product string (compat) */
    int usb_sony;          /* 1 = Sony USB Audio dock/headset */
    int usb_esp;           /* 1 = ESP32-S3 PS5 Audio Sink */
    char usb_sony_name[48];
    char usb_esp_name[48];
    /* status (stream loop → web) */
    char token[HB_TOKEN_LEN + 1];  /* hex, set once by ctl_init() */
    char version[16];
    char state[32];        /* idle / connecting / streaming / reconnecting / paused */
    char device[64];
    char url[64];
    char detail[96];       /* full status line (e.g. "waiting-selection 3") */
    char why[16];          /* short disconnect reason key, "" if none */
    char devices_path[96]; /* devices.json written by the scan */
    int lat_total, lat_capture, lat_packet, lat_queue, lat_radio, lat_sink; /* estimate, ms */
    int lat_sink_reported; /* lat_sink from an AVDTP delay report */
    char select_path[96];  /* select.txt read by the chooser */
    char saved_path[96];   /* saved.json: paired headsets (no keys) */
    int hs_volume;         /* 0..127, -1 unknown */
    int avrcp;             /* btlink_avrcp_state() bits */
    long pkts, frames, empty_reads, uptime_s;
    int peak_milli;        /* capture peak x1000 (last second) */
    int out_peak_milli;    /* after gain/limiter */
    char codec[24];        /* e.g. "SBC" / "SBC-XQ" (empty = none) */
    int sample_rate, bitpool, backlog;
    int audio_src;         /* 1 USB 3D audio (kernel buffer), 2 Avcap2 stereo mix, 0 none */
    int per_packet;        /* SBC frames per media packet */
    int bitpool_lo, bitpool_hi; /* adaptive range */
    long dropped;          /* media packets dropped (radio too slow) */
    int xq_low;            /* SBC-XQ held under HB_XQ_LOW_BP: tell the page */
    int chip_vid, chip_pid; /* Bluetooth controller USB IDs, -1 until known */
    int chip_family;       /* HB_BT_FAMILY_* from btchip.h (HCI identity) */
    int bt_external;       /* 1: a USB adapter (ours alone), 0: console chip */
    char bt_node[20];      /* its ugen node, "" until known */
    char bt_pref[20];      /* auto|internal|usb|ugenX.Y from the adapter file */
#define HB_BT_NODES_MAX 8
#define HB_BT_ADAPTER_LABEL 24
    int bt_nodes_n;        /* candidate ugen nodes for Settings (legacy) */
    char bt_nodes[HB_BT_NODES_MAX][20]; /* "ugenX.Y" without /dev/ */
    /* Real Bluetooth adapters for the Settings picker (hubs filtered out). */
    int bt_adapters_n;
    struct {
        char node[20];     /* ugenX.Y */
        char label[HB_BT_ADAPTER_LABEL]; /* Realtek, CSR, Console chip, Realtek 2 */
        int vid, pid;
        int internal;      /* 1 = console chip */
    } bt_adapters[HB_BT_NODES_MAX];
    int req_adapter;       /* page picked a controller: reopen Bluetooth */
#define HB_EVENT_N   14
#define HB_EVENT_LEN 80
    char events[HB_EVENT_N][HB_EVENT_LEN]; /* last codec switches / disconnects */
    long event_t[HB_EVENT_N]; /* monotonic second each line was last logged */
    int event_n;
    unsigned cmd_seq;      /* bumped by the web thread for each select.txt command */
    /* headset extras (stream loop -> web) */
    int battery;           /* AVRCP battery status 0..4, -1 unknown */
    long page_seen_ms;          /* last /api/status from a browser (monotonic ms) */
    unsigned long status_polls; /* /api/status requests: the page is open while it moves */
    int batt_pct;          /* HFP battery percent 0..100, -1 unknown */
    int batt_src;          /* 0 none, 1 HF indicator (exact), 2 Apple (10 % steps) */
    int batt_chg;          /* 1 charging (HFP dock), 0 not, -1 unknown */
    int batt_none;         /* connected a while, the headset reported nothing */
    int hs_moves;          /* volume changes made on the headset itself */
    int key_vol;           /* earbud next / previous keys change the volume (all headsets, default on) */
    int key_vol_dirty;     /* write key_vol down */
    int auto_connect;      /* auto-reconnect to last headset on startup when using a USB adapter (default on) */
    int auto_connect_dirty; /* write auto_connect down */
    int link_rssi, link_lq; /* HCI Read RSSI (127 unknown) / Link Quality (-1 unknown) */
    int link_score;        /* 0..100, -1 unknown (linkq.h) */
    int drops_min;         /* media packets dropped per minute (smoothed) */
    /* running game + its profile */
    int game_avail;        /* game detection works on this firmware */
    char game_id[16];      /* "" no game */
    char game_name[48];
    int game_profile;      /* a profile is saved for game_id */
    int game_active;       /* that profile is applied now */
    int req_game;          /* page: 1 save for this game, 2 forget it */
    char req_game_drop[16]; /* page: forget this saved game (any, not just the running one) */
    int game_exact;        /* the profile on now is this headset's own */
    char game_from[32];    /* else: the headset it was saved on ("" none) */
    int game_dirty;        /* sound differs from this headset's profile: Update Game Profile */
    char req_game_hs[16];  /* page: drop (req_game_hs_do 1) or use now (2) one headset's profile */
    unsigned char req_game_hs_addr[6];
    int req_game_hs_do;
    int games_n;           /* saved games, newest first (for the Games list) */
    char games_id[32][16];
    char games_name[32][48];
    int games_hs_n[32];    /* headsets with a profile for that game, newest first */
    unsigned char games_hs[32][4][6];
    char games_hsname[32][4][32];
    unsigned char games_hs_cur[32][4];   /* it is the headset in use */
    int lat_backoff_ms;    /* low buffer target stepped back this much (drops) */
    int latency_auto;      /* adaptive latency on (per headset); the slider is manual */
    int lat_auto_ms;       /* adaptive latency: target in effect now, 0 = not streaming */
    int lat_normal_ms;     /* last delay estimate at the default 200 ms target, 0 none */
    /* backup / restore */
    int req_reload;        /* restore wrote new settings: reload them */
    /* device rename (web -> main loop) */
    int req_rename;                  /* 1 = pending rename */
    unsigned char req_rename_addr[6]; /* wire-order address (matching paired_find) */
    char req_rename_name[64];        /* cleaned UTF-8 name */
    char state_dir[64];    /* /data/hearbridge (tests point it elsewhere) */
    char mnt_root[32];     /* /mnt (USB drives at <mnt_root>/usbN) */
    long t0_s;             /* monotonic seconds at ctl_init (uptime base) */
} hb_ctl;

extern hb_ctl g_ctl;

void ctl_init(hb_ctl *c, const char *version);
/* New random c->token (128 bits as 32 hex digits): /dev/urandom, or a
 * clock/pid mix when it cannot be read. Called by ctl_init(). */
void ctl_new_token(hb_ctl *c);
/* Zero the per-link status (counters, format, AVRCP, meters); with
 * drop_device also forget the device name. Caller holds the lock. */
void ctl_clear_link(hb_ctl *c, int drop_device);
/* Remember one short line for the page (codec switch or disconnect).
 * Drops the oldest when the list is full. Locks itself. */
void ctl_event(hb_ctl *c, const char *line);
/* Same, caller already holds the lock. */
void ctl_event_locked(hb_ctl *c, const char *line);
/* Ages of the logged lines, oldest first, in seconds before now_s (a
 * monotonic second, as ctl_mono_s gives): "[120,4,0]". Same order and count
 * as the events array; ages, not clock times, so a wrong console clock does
 * not matter. Length written, or -1 if it does not fit. Lock held by the caller. */
int ctl_event_ages_locked(const hb_ctl *c, long now_s, char *out, int cap);
long ctl_mono_s(void);
/* Seconds since HearBridge started. */
long ctl_uptime_s(const hb_ctl *c);
#define CTL_LOCK(c)   pthread_mutex_lock(&(c)->mu)
#define CTL_UNLOCK(c) pthread_mutex_unlock(&(c)->mu)

/* Effective software gain (x1000) from base gain, mute and headset volume.
 * hs_volume < 0 (no absolute volume) → base gain only. */
int ctl_effective_gain_milli(int gain_pct, int muted, int hs_volume);

#endif

/* Developed by X-F1REBALL-X.
 * Home-screen tile: a tiny title folder <root>/<id>/sce_sys/{param.json,icon0.png}
 * whose param.json carries a deep link to the control page. The file side lives
 * here (host-testable); tile_sys.c asks the console to register / drop it. */
#ifndef HB_TILE_H
#define HB_TILE_H

#include <stddef.h>

#define HB_TILE_ID    "HRBG00001"
#define HB_TILE_NAME  "HearBridge"
#define HB_TILE_ROOT  "/user/app"
/* #33: the tile opens /start on the payload's own server. That page carries
 * an AppCache manifest (like the WK Autoloader tile), so WebKit keeps a copy
 * and the tile still shows "load the payload first" when the payload is not
 * running and when system Wi-Fi is down. file:// did not open at all on
 * hardware (1.3.3 local test), so it is not used. */
#define HB_TILE_URL   "http://127.0.0.1:6767/start"   /* default; main.c builds it from the live port */

/* Bump when param.json changes in a way an installed tile only picks up by
 * being installed again (2: Media->Games; 3: file:// deeplink; 4: Games->Media
 * again per X poll / #22; 5: http://127.0.0.1:8090/start with AppCache, file://
 * did not open; 6: start page with several probes, same link; 7: no "PS5" on the page). The installer keeps the version it last installed
 * in HB_TILE_VER_PATH; a mismatched version triggers uninstall + re-register.
 * Media->Games once left a leftover Media icon when uninstall was skipped or
 * the Shell kept a stale tab entry — version 4 hardens that path. */
#define HB_TILE_VERSION  "11"  /* 11: port 6767 (#41), link follows the live port;  10: explanation page stays, silent retries; 9: Checking state shows only title + Checking...; 8: clear offline page; 7: no PS5 on the page; 6: probes; 5: Media + AppCache (#22, #33) */
#define HB_TILE_VER_PATH "/data/hearbridge/tile.ver"

/* 1 when stored tile version (text of HB_TILE_VER_PATH, NULL if missing)
 * is not HB_TILE_VERSION. Independent of whether the console reports the
 * title as installed — used so we still attempt uninstall on a bump. */
int tile_version_mismatch(const char *stored);

/* 1 when an installed tile (installed != 0) was put there by another tile
 * version (stored: text of HB_TILE_VER_PATH, NULL if missing). */
int tile_needs_reinstall(const char *stored, int installed);

/* #18: 1 when tile_install() has to call the installer at all. Not when the
 * title is already installed by this tile version with the same files:
 * InstallAll(0) (the fallback when TitleDir is missing) rescans every title
 * and resets the icons of all installed pkgs, so it must not run on every
 * start. installed: 1 yes, 0 no, -1 unknown (= register). files_changed:
 * tile_files_put() result (1 written, 0 identical). */
int tile_should_register(const char *stored, int installed, int files_changed);

/* The start page (src/web/start.html, served by http.c at /start and kept by
 * WebKit through /hb.appcache): checks whether HearBridge answers and either
 * opens the control page or explains, in the user's language, that the ELF
 * must be loaded first. */
#define HB_TILE_START_URL HB_TILE_URL

/* param.json text for the tile with this deep link; length, or -1. */
int tile_manifest(char *out, size_t cap, const char *url);

/* Create/refresh the folder under root (param.json, icon0.png and, when
 * html is given, start.html). 1 = something written, 0 = already identical,
 * -1 = error. */
int tile_files_put(const char *root, const char *url,
                   const unsigned char *png, size_t png_len,
                   const unsigned char *html, size_t html_len);

/* Delete exactly what tile_files_put created. */
void tile_files_drop(const char *root);

/* Write param.json, icon0.png and (when html is given) start.html every
 * time, even when they are already identical. 0 on success, -1 on error. */
int tile_files_write(const char *root, const char *url,
                     const unsigned char *png, size_t png_len,
                     const unsigned char *html, size_t html_len);

/* Where the console keeps the metadata of registered titles. */
#define HB_TILE_APPMETA "/user/appmeta/" HB_TILE_ID

/* Legacy marker written by 1.0.1 and the first fw13.60 build. It is no
 * longer consulted (it survives a delete from the home screen) and is
 * removed on start. */
#define HB_TILE_LEGACY_MARK HB_TILE_ROOT "/" HB_TILE_ID "/sce_sys/.hb_registered"

/* The installer calls tile_register() needs. Any pointer may be NULL
 * (= not available on this firmware). */
typedef struct {
    int (*init)(void);
    int (*term)(void);
    int (*title_dir)(const char *title_id, const char *dir, void *opt);
    int (*install_all)(void *opt);
    int (*app_exists)(const char *title_id, int *exists);
    int (*meta_exists)(const char *title_id);   /* 1 if /user/appmeta/<id> exists */
} tile_ops;

/* What tile_install() did, step by step (log line / diagnostics). */
typedef struct {
    int files_errno;        /* tile_files_write failed with this errno */
    int files_failed;
    int legacy_marker;      /* the old marker was present (and removed) */
    unsigned long long authid_before, authid_used;
    int meta_before, meta_after;     /* /user/appmeta/<id> before / after */
    int init_called, init_rc, init_errno;
    int titledir_found, titledir_called, titledir_rc, titledir_errno;
    int all_found, all_called, all_rc, all_errno;
    int exists_found, exists_rc, exists;   /* exists: 1 yes, 0 no, -1 unknown */
    int already;            /* install returned an error but the title is installed */
    int skipped;            /* already installed, same version and files: installer not called (#18) */
    int plain_failed;       /* the attempt with the payload's own rights failed ... */
    int plain_code;         /* ... with this code ... */
    const char *plain_at;   /* ... at this step; then retried with raised rights */
    int result;             /* 0 = icon registered */
    int code;               /* failing return code for the toast */
    const char *failed;     /* failing step for the toast, or NULL */
} tile_report;

/* Register HB_TILE_ID from HB_TILE_ROOT on every call (no "already
 * installed" shortcut): per-title install first, InstallAll(0) if that is
 * missing or fails. A non-zero code counts as success when the console
 * says the title is installed afterwards (AppExists = 1; if AppExists is
 * unavailable, when /user/appmeta/<id> exists), so re-registering an
 * installed title never reports a failure. Fills *r; returns r->result. */
int tile_register(const tile_ops *ops, tile_report *r);

/* Runtime fallback instead of a per-firmware build: tile_register() with
 * the payload's own rights first (the path tested on fw 10.20); only when
 * that fails, raise() (e.g. switch to ShellCore, needed on newer firmware
 * such as 13.60), register once more and lower() again. raise returns the
 * authid now in effect (stored in r->authid_used). raise/lower may be NULL
 * (no retry). Returns r->result. */
int tile_register_fallback(const tile_ops *ops, tile_report *r,
                           unsigned long long (*raise)(void *ctx),
                           void (*lower)(void *ctx), void *ctx);

/* One-line summary of the steps ("init 0; TitleDir 0 ..."). */
int tile_report_line(const tile_report *r, char *out, size_t cap);

/* Console side (tile_sys.c). url NULL = HB_TILE_URL. 0 on success.
 * rep (may be NULL) receives the step-by-step results. */
int tile_install(const char *url, tile_report *rep);
int tile_uninstall(void);

#endif

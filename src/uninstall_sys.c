/* uninstall_sys.c - console side of "Remove HearBridge" (#60). */
#include "uninstall.h"
#include "log.h"
#include "notify.h"
#include "tile.h"

#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <ps5/kernel.h>

/* opendir/readdir/closedir were not imported by 1.0.2: looked up at run
 * time (see hci_usb.c, check_imports.sh). */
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

static opendir_fn g_od;
static readdir_fn g_rd;
static closedir_fn g_cd;

static int dir_api(void)
{
    if (!g_od) g_od = (opendir_fn)libc_sym("opendir");
    if (!g_rd) g_rd = (readdir_fn)libc_sym("readdir");
    if (!g_cd) g_cd = (closedir_fn)libc_sym("closedir");
    return g_od && g_rd && g_cd;
}

static void write_mark(long t)
{
    FILE *f = fopen(HB_UN_MARK, "w");
    if (f) { fprintf(f, "%ld\n", t); fclose(f); }
}

/* Wall clock seconds. time() and fscanf were not imported by 1.0.2. */
static long wall_s(void)
{
    struct timespec ts;
    return clock_gettime(CLOCK_REALTIME, &ts) == 0 ? (long)ts.tv_sec : 0;
}

int hb_un_blocked(void)
{
    char line[32] = "";
    long last = 0, now = wall_s();
    FILE *f = fopen(HB_UN_MARK, "r");
    if (!f) return 0;
    if (!fgets(line, (int)sizeof line, f) || sscanf(line, "%ld", &last) != 1) last = 0;
    fclose(f);
    if (hb_un_reenable(last, now)) {
        unlink(HB_UN_MARK);
        notify("HearBridge: turned back on");
        return 0;
    }
    write_mark(now);          /* a second start within 90 s turns it back on */
    return 1;
}

/* Usual places a loader starts payloads from at boot. */
static const char *const g_autoload[] = {
    "/data/ps5_autoloader", "/data/etaHEN/payloads", "/data/payloads",
    "/mnt/usb0/ps5_autoloader", "/mnt/usb1/ps5_autoloader", "/mnt/usb2/ps5_autoloader",
    "/mnt/usb3/ps5_autoloader", "/mnt/usb4/ps5_autoloader", "/mnt/usb5/ps5_autoloader",
    "/mnt/usb6/ps5_autoloader", "/mnt/usb7/ps5_autoloader",
};

static int disable_in(const char *dir)
{
    char names[16][128], from[400], to[420];
    struct dirent *e;
    DIR *d;
    int n = 0, i, done = 0;

    if (!(d = g_od(dir))) return 0;
    while ((e = g_rd(d)) && n < 16)
        if (hb_un_is_our_elf(e->d_name))
            snprintf(names[n++], sizeof names[0], "%.127s", e->d_name);
    g_cd(d);
    for (i = 0; i < n; i++) {
        snprintf(from, sizeof from, "%s/%s", dir, names[i]);
        snprintf(to, sizeof to, "%s.disabled", from);
        if (rename(from, to) == 0) {
            log_line("uninstall: autoload copy disabled: %s", to);
            done++;
        } else {
            log_line("uninstall: could not rename %s", from);
        }
    }
    return done;
}

int hb_un_prepare(void)
{
    size_t i;
    int n = 0;
    log_line("uninstall: removing the home-screen icon");
    (void)tile_uninstall();
    if (!dir_api()) {
        log_line("uninstall: directory listing unavailable, autoload folders not checked");
        return 0;
    }
    for (i = 0; i < sizeof g_autoload / sizeof *g_autoload; i++)
        n += disable_in(g_autoload[i]);
    log_line("uninstall: %d autoload copy(ies) disabled", n);
    return n;
}

/* Files and folders under p, then p. depth guards against loops. */
static void rm_tree(const char *p, int depth)
{
    char names[64][128], sub[512];
    struct stat st;
    struct dirent *e;
    DIR *d;
    int n, i, more = 1;

    if (stat(p, &st) != 0) return;
    if (!S_ISDIR(st.st_mode)) { unlink(p); return; }
    while (more && depth < 6 && (d = g_od(p))) {
        n = 0;
        more = 0;
        while ((e = g_rd(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            if (n == 64) { more = 1; break; }
            snprintf(names[n++], sizeof names[0], "%.127s", e->d_name);
        }
        g_cd(d);
        for (i = 0; i < n; i++) {
            snprintf(sub, sizeof sub, "%s/%s", p, names[i]);
            rm_tree(sub, depth + 1);
        }
    }
    rmdir(p);
}

void hb_un_finish(const char *dir, int disabled)
{
    struct stat st;
    if (dir_api()) rm_tree(dir, 0);
    write_mark(0);
    if (stat(dir, &st) == 0)
        notify("HearBridge removed, but %s could not be deleted. Delete it by FTP.", dir);
    else if (disabled > 0)
        notify("HearBridge removed. %d autoload copy(ies) disabled.", disabled);
    else
        notify("HearBridge removed. If your loader starts it at boot, remove it there too.");
}

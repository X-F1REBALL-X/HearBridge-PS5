/* Developed by X-F1REBALL-X. */
#include "tile.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int tile_manifest(char *out, size_t cap, const char *url)
{
    static const char *langs[] = { "en-US", "en-GB", "es-ES", "fr-FR", "de-DE", "pt-BR",
                                   "ru-RU", "ja-JP", "zh-Hans", "it-IT", "ar-AE", "he-IL" };
    size_t i, len = 0;
    int n;

    n = snprintf(out, cap,
                 "{\n  \"titleId\": \"%s\",\n  \"applicationCategoryType\": 65536,\n  \"contentBadgeType\": 1,\n"
                 "  \"deeplinkUri\": \"%s\",\n  \"localizedParameters\": {\n"
                 "    \"defaultLanguage\": \"en-US\"", HB_TILE_ID, url && url[0] ? url : HB_TILE_URL);
    if (n < 0 || (size_t)n >= cap) return -1;
    len = (size_t)n;
    for (i = 0; i < sizeof langs / sizeof *langs; i++) {
        n = snprintf(out + len, cap - len, ",\n    \"%s\": { \"titleName\": \"%s\" }",
                     langs[i], HB_TILE_NAME);
        if (n < 0 || (size_t)n >= cap - len) return -1;
        len += (size_t)n;
    }
    n = snprintf(out + len, cap - len, "\n  }\n}\n");
    if (n < 0 || (size_t)n >= cap - len) return -1;
    return (int)(len + (size_t)n);
}

int tile_version_mismatch(const char *stored)
{
    char v[16];
    size_t n = 0;
    if (!stored) return 1;
    while (stored[n] && stored[n] != '\r' && stored[n] != '\n' && stored[n] != ' ' && n < sizeof v - 1) {
        v[n] = stored[n];
        n++;
    }
    v[n] = 0;
    return strcmp(v, HB_TILE_VERSION) != 0;
}

int tile_needs_reinstall(const char *stored, int installed)
{
    if (!installed) return 0;
    return tile_version_mismatch(stored);
}

int tile_should_register(const char *stored, int installed, int files_changed)
{
    if (installed != 1) return 1;                  /* missing or unknown */
    if (tile_needs_reinstall(stored, installed)) return 1;
    return files_changed != 0;                     /* new link (port) or icon */
}

/* 1 if path already holds exactly buf. */
static int holds(const char *path, const void *buf, size_t len)
{
    unsigned char chunk[4096];
    const unsigned char *p = buf;
    size_t off = 0, got;
    struct stat st;
    FILE *f;

    if (stat(path, &st) || (size_t)st.st_size != len || !(f = fopen(path, "rb"))) return 0;
    while ((got = fread(chunk, 1, sizeof chunk, f)) > 0) {
        if (off + got > len || memcmp(chunk, p + off, got)) { fclose(f); return 0; }
        off += got;
    }
    fclose(f);
    return off == len;
}

/* Write via a temp file + rename so a half-written icon never shows up. */
static int store(const char *path, const void *buf, size_t len)
{
    char tmp[512];
    FILE *f;
    int ok;

    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    if (!(f = fopen(tmp, "wb"))) return -1;
    ok = fwrite(buf, 1, len, f) == len;
    if (fclose(f)) ok = 0;
    if (!ok || rename(tmp, path)) { unlink(tmp); return -1; }
    return 0;
}

static int ensure_dir(const char *p)
{
    return (mkdir(p, 0777) == 0 || errno == EEXIST) ? 0 : -1;
}

#define P_APP 256
#define P_SYS (P_APP + 16)
#define P_FILE (P_SYS + 16)

static void paths(const char *root, char app[P_APP], char sys[P_SYS],
                  char man[P_FILE], char ico[P_FILE])
{
    snprintf(app, P_APP, "%.200s/%s", root, HB_TILE_ID);
    snprintf(sys, P_SYS, "%s/sce_sys", app);
    snprintf(man, P_FILE, "%s/param.json", sys);
    snprintf(ico, P_FILE, "%s/icon0.png", sys);
}

int tile_files_put(const char *root, const char *url,
                   const unsigned char *png, size_t png_len,
                   const unsigned char *html, size_t html_len)
{
    char app[P_APP], sys[P_SYS], man[P_FILE], ico[P_FILE], js[2048], st[P_FILE];
    int jl, wrote = 0;

    if ((jl = tile_manifest(js, sizeof js, url)) < 0) return -1;
    paths(root, app, sys, man, ico);
    if (ensure_dir(app) || ensure_dir(sys)) return -1;
    if (!holds(man, js, (size_t)jl)) {
        if (store(man, js, (size_t)jl)) return -1;
        wrote = 1;
    }
    if (!holds(ico, png, png_len)) {
        if (store(ico, png, png_len)) return -1;
        wrote = 1;
    }
    snprintf(st, sizeof st, "%s/start.html", app);
    if (html && !holds(st, html, html_len)) {      /* page only: no re-register needed */
        if (store(st, html, html_len)) return -1;
    }
    return wrote;
}

void tile_files_drop(const char *root)
{
    char app[P_APP], sys[P_SYS], man[P_FILE], ico[P_FILE];

    paths(root, app, sys, man, ico);
    unlink(man);
    unlink(ico);
    {
        char st[P_FILE];
        snprintf(st, sizeof st, "%s/start.html", app);
        unlink(st);
    }
    rmdir(sys);
    rmdir(app);
}

int tile_files_write(const char *root, const char *url,
                     const unsigned char *png, size_t png_len,
                     const unsigned char *html, size_t html_len)
{
    char app[P_APP], sys[P_SYS], man[P_FILE], ico[P_FILE], js[2048], st[P_FILE];
    int jl;

    if ((jl = tile_manifest(js, sizeof js, url)) < 0) return -1;
    paths(root, app, sys, man, ico);
    if (ensure_dir(app) || ensure_dir(sys)) return -1;
    if (store(man, js, (size_t)jl) || store(ico, png, png_len)) return -1;
    snprintf(st, sizeof st, "%s/start.html", app);
    if (html) { if (store(st, html, html_len)) return -1; }
    else unlink(st);                                /* file:// page of an earlier build */
    return 0;
}

int tile_register(const tile_ops *ops, tile_report *r)
{
    int ok = 0;

    r->titledir_found = ops->title_dir != NULL;
    r->all_found = ops->install_all != NULL;
    r->exists_found = ops->app_exists != NULL;
    r->exists = -1;
    r->meta_before = ops->meta_exists ? ops->meta_exists(HB_TILE_ID) : 0;

    if (ops->init) {
        errno = 0;
        r->init_called = 1;
        r->init_rc = ops->init();
        r->init_errno = errno;
    }
    if (r->init_rc) {
        r->failed = "installer init";
        r->code = r->init_rc;
        r->meta_after = r->meta_before;
        r->result = -1;
        return -1;
    }
    if (ops->title_dir) {
        errno = 0;
        r->titledir_called = 1;
        r->titledir_rc = ops->title_dir(HB_TILE_ID, HB_TILE_ROOT "/", NULL);
        r->titledir_errno = errno;
        ok = r->titledir_rc == 0;
    }
    if (!ok && ops->install_all) {
        errno = 0;
        r->all_called = 1;
        r->all_rc = ops->install_all(NULL);
        r->all_errno = errno;
        ok = r->all_rc == 0;
    }
    if (ops->app_exists) {
        int e = 0;
        r->exists_rc = ops->app_exists(HB_TILE_ID, &e);
        r->exists = r->exists_rc == 0 ? (e != 0) : -1;
    }
    if (ops->term) ops->term();
    r->meta_after = ops->meta_exists ? ops->meta_exists(HB_TILE_ID) : 0;

    if (!ok) {
        /* e.g. "already installed": fine as long as the console has it. */
        int installed = r->exists == 1 || (r->exists < 0 && r->meta_after);
        if (installed) {
            r->already = 1;
            ok = 1;
        } else if (r->all_called) {
            r->failed = "InstallAll"; r->code = r->all_rc;
        } else if (r->titledir_called) {
            r->failed = "TitleDir"; r->code = r->titledir_rc;
        } else {
            r->failed = "no install function"; r->code = -1;
        }
    }
    r->result = ok ? 0 : -1;
    return r->result;
}

static const char *yn(int v) { return v ? "yes" : "no"; }

#define ADD(...) do { if ((size_t)n < cap) n += snprintf(out + n, cap - (size_t)n, __VA_ARGS__); } while (0)

int tile_register_fallback(const tile_ops *ops, tile_report *r,
                           unsigned long long (*raise)(void *ctx),
                           void (*lower)(void *ctx), void *ctx)
{
    tile_report first;

    if (tile_register(ops, r) == 0 || !raise) return r->result;
    first = *r;
    /* Start the second attempt with a clean step record; keep what
     * happened before registering (files, marker, original authid). */
    memset(r, 0, sizeof *r);
    r->files_errno = first.files_errno;
    r->files_failed = first.files_failed;
    r->legacy_marker = first.legacy_marker;
    r->authid_before = first.authid_before;
    r->plain_failed = 1;
    r->plain_code = first.code;
    r->plain_at = first.failed;
    r->authid_used = raise(ctx);
    (void)tile_register(ops, r);
    if (lower) lower(ctx);
    return r->result;
}

int tile_report_line(const tile_report *r, char *out, size_t cap)
{
    int n = 0;

    if (!cap) return 0;
    out[0] = 0;
    if (r->files_failed) {
        ADD("files ERROR (errno %d)", r->files_errno);
    } else if (r->skipped) {
        ADD("already installed (tile %s), installer not called", HB_TILE_VERSION);
    } else {
        ADD("files rewritten");
        if (r->legacy_marker) ADD(" (old marker removed)");
        ADD("; appmeta before %s", yn(r->meta_before));
        if (r->plain_failed)
            ADD("; own rights failed at %s (%#x), retried with raised rights",
                r->plain_at ? r->plain_at : "?", (unsigned)r->plain_code);
        if (r->authid_used) ADD("; authid %#llx -> %#llx", r->authid_before, r->authid_used);
        if (r->init_called) ADD("; init %#x (errno %d)", (unsigned)r->init_rc, r->init_errno);
        if (!r->init_rc) {
            ADD("; TitleDir %s", r->titledir_found ? "found" : "NOT FOUND");
            if (r->titledir_called)
                ADD(" -> %#x (errno %d)", (unsigned)r->titledir_rc, r->titledir_errno);
            if (r->all_called)
                ADD("; InstallAll -> %#x (errno %d)", (unsigned)r->all_rc, r->all_errno);
            else if (!r->all_found)
                ADD("; InstallAll NOT FOUND");
            if (!r->exists_found) ADD("; AppExists NOT FOUND");
            else if (r->exists < 0) ADD("; AppExists failed %#x", (unsigned)r->exists_rc);
            else ADD("; AppExists %s", r->exists ? "yes" : "no");
            ADD("; appmeta after %s", yn(r->meta_after));
            if (r->already) ADD("; install code treated as success: title is already installed");
        }
    }
    if (r->result)
        ADD("; RESULT failed at %s (%#x)", r->failed ? r->failed : "?", (unsigned)r->code);
    else
        ADD("; RESULT ok");
    if ((size_t)n >= cap) n = (int)cap - 1;
    return n;
}

#undef ADD

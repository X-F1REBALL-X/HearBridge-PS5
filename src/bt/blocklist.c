/* Developed by X-F1REBALL-X. */
#include "blocklist.h"

#include <pthread.h>
#include <stdio.h>
#include <string.h>

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
/* kind: 0 manual, 1 auto (a controller seen), 2 allowed (user unblocked an
 * auto entry: never auto-added again, not blocked). */
static unsigned char g_addr[HB_BLOCK_MAX][6];
static unsigned char g_kind[HB_BLOCK_MAX];
static char g_name[HB_BLOCK_MAX][HB_BLOCK_NAME];    /* "" = no name */
static int g_n;
static const char *const k_kind[] = { "manual", "auto", "allow" };
static char g_path[128] = HB_BLOCK_PATH;

static int hexv(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') c += 'a' - 'A';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

int hb_block_parse(const char *s, unsigned char out[6])
{
    int i, hi, lo;
    if (!s) return 0;
    while (*s == ' ' || *s == '\t') s++;
    for (i = 0; i < 6; i++) {
        hi = hexv((unsigned char)s[0]);
        lo = hi < 0 ? -1 : hexv((unsigned char)s[1]);
        if (lo < 0) return 0;
        out[i] = (unsigned char)(hi << 4 | lo);
        s += 2;
        if (i < 5) {
            if (*s != ':' && *s != '-') return 0;
            s++;
        }
    }
    return !(*s && *s != '\r' && *s != '\n' && *s != ' ' && *s != '&');
}

/* src -> dst (HB_BLOCK_NAME bytes): control characters dropped (the file
 * is one entry per line), spaces trimmed, a too long name cut at a whole
 * UTF-8 character. */
static void clean_name(char *dst, const char *src)
{
    size_t n = 0, cut, need;
    unsigned char lead;
    while (src && *src == ' ') src++;
    for (; src && *src && n + 1 < HB_BLOCK_NAME; src++) {
        unsigned char ch = (unsigned char)*src;
        if (ch < 0x20 || ch == 0x7f) continue;
        dst[n++] = (char)ch;
    }
    cut = n;                                    /* start of the last character */
    while (cut > 0 && ((unsigned char)dst[cut - 1] & 0xC0) == 0x80) cut--;
    if (cut > 0) {
        lead = (unsigned char)dst[cut - 1];
        need = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : lead >= 0xC0 ? 2 : 1;
        if (n - (cut - 1) < need) n = cut - 1;  /* cut in the middle: drop it */
    }
    while (n > 0 && dst[n - 1] == ' ') n--;
    dst[n] = 0;
}

/* "word" at *p, followed by a space or the end of the line: skip it. */
static int word(const char **p, const char *w)
{
    size_t l = strlen(w);
    if (strncmp(*p, w, l) || ((*p)[l] && (*p)[l] != ' ' && (*p)[l] != '\r' && (*p)[l] != '\n'))
        return 0;
    *p += l;
    return 1;
}

static int find(const unsigned char a[6])
{
    int i;
    for (i = 0; i < g_n; i++)
        if (!memcmp(g_addr[i], a, 6)) return i;
    return -1;
}

static int save_locked(void)
{
    char tmp[140];
    FILE *f;
    int i, ok;
    snprintf(tmp, sizeof tmp, "%s.tmp", g_path);
    f = fopen(tmp, "w");
    if (!f) return 0;
    for (i = 0; i < g_n; i++)
        fprintf(f, "%02X:%02X:%02X:%02X:%02X:%02X %s%s%s\n", g_addr[i][0], g_addr[i][1],
                g_addr[i][2], g_addr[i][3], g_addr[i][4], g_addr[i][5], k_kind[g_kind[i]],
                g_name[i][0] ? " " : "", g_name[i]);
    ok = fclose(f) == 0;
    return ok && rename(tmp, g_path) == 0;
}

int hb_block_load(const char *path)
{
    FILE *f;
    char line[160];
    unsigned char a[6];
    int n;
    pthread_mutex_lock(&mu);
    if (path) snprintf(g_path, sizeof g_path, "%s", path);
    g_n = 0;
    f = fopen(g_path, "r");
    if (f) {
        while (g_n < HB_BLOCK_MAX && fgets(line, sizeof line, f))
            if (hb_block_parse(line, a) && find(a) < 0) {
                /* the kind is the word after the address, the rest of the line is the name */
                const char *p = line + 17;
                while (*p == ' ') p++;
                g_kind[g_n] = word(&p, "allow") ? 2 : word(&p, "auto") ? 1 : 0;
                if (!g_kind[g_n]) word(&p, "manual");
                clean_name(g_name[g_n], p);
                memcpy(g_addr[g_n++], a, 6);
            }
        fclose(f);
    }
    n = g_n;
    pthread_mutex_unlock(&mu);
    return n;
}

int hb_block_has(const unsigned char addr[6])
{
    int r;
    if (!addr) return 0;
    pthread_mutex_lock(&mu);
    r = find(addr);
    r = r >= 0 && g_kind[r] != 2;
    pthread_mutex_unlock(&mu);
    return r;
}

/* nm: a cleaned name, "" keeps the entry's own one */
static int add_locked(const unsigned char addr[6], int kind, const char *nm)
{
    int i = find(addr);
    if (i >= 0) {
        if (kind == 1) return 0;                /* auto: never over a user choice */
        if (g_kind[i] == kind && (!nm[0] || !strcmp(g_name[i], nm))) return 1;
        g_kind[i] = (unsigned char)kind;
        if (nm[0]) snprintf(g_name[i], HB_BLOCK_NAME, "%s", nm);
        return save_locked();
    }
    if (g_n >= HB_BLOCK_MAX) return 0;
    memcpy(g_addr[g_n], addr, 6);
    snprintf(g_name[g_n], HB_BLOCK_NAME, "%s", nm);
    g_kind[g_n++] = (unsigned char)kind;
    return save_locked();
}

int hb_block_add_named(const unsigned char addr[6], const char *name)
{
    char nm[HB_BLOCK_NAME];
    int ok;
    clean_name(nm, name);
    pthread_mutex_lock(&mu);
    ok = add_locked(addr, 0, nm);
    pthread_mutex_unlock(&mu);
    return ok;
}

int hb_block_add(const unsigned char addr[6])
{
    return hb_block_add_named(addr, NULL);
}

int hb_block_rename(const unsigned char addr[6], const char *name)
{
    char nm[HB_BLOCK_NAME];
    int i, ok = 0;
    clean_name(nm, name);
    pthread_mutex_lock(&mu);
    i = find(addr);
    if (i >= 0) {
        ok = 1;
        if (strcmp(g_name[i], nm)) {
            snprintf(g_name[i], HB_BLOCK_NAME, "%s", nm);
            ok = save_locked();
        }
    }
    pthread_mutex_unlock(&mu);
    return ok;
}

int hb_block_remove(const unsigned char addr[6])
{
    int i, ok = 1;
    pthread_mutex_lock(&mu);
    i = find(addr);
    if (i >= 0 && g_kind[i] == 1) {
        g_kind[i] = 2;                          /* unblocked: remembered as allowed */
        ok = save_locked();
    } else if (i >= 0) {
        memmove(g_addr[i], g_addr[i + 1], (size_t)(g_n - i - 1) * 6);
        memmove(g_kind + i, g_kind + i + 1, (size_t)(g_n - i - 1));
        memmove(g_name[i], g_name[i + 1], (size_t)(g_n - i - 1) * HB_BLOCK_NAME);
        g_n--;
        ok = save_locked();
    }
    pthread_mutex_unlock(&mu);
    return ok;
}

int hb_block_json(char *out, int cap)
{
    int i, len, w;
    if (!out || cap < 64) return -1;
    pthread_mutex_lock(&mu);
    len = snprintf(out, (size_t)cap, "{\"blocked\":[");
    /* room for one entry: 60 bytes + the name, every byte escaped at worst */
    for (i = 0, w = 0; i < g_n && len + 64 + 2 * HB_BLOCK_NAME < cap; i++) {
        const char *s;
        if (g_kind[i] == 2) continue;
        len += snprintf(out + len, (size_t)(cap - len),
                        "%s{\"addr\":\"%02X:%02X:%02X:%02X:%02X:%02X\",\"auto\":%d,\"name\":\"",
                        w++ ? "," : "", g_addr[i][0], g_addr[i][1], g_addr[i][2],
                        g_addr[i][3], g_addr[i][4], g_addr[i][5], g_kind[i] == 1);
        for (s = g_name[i]; *s; s++) {          /* no control characters in a name */
            if (*s == '"' || *s == '\\') out[len++] = '\\';
            out[len++] = *s;
        }
        out[len++] = '"';
        out[len++] = '}';
        out[len] = 0;
    }
    pthread_mutex_unlock(&mu);
    if (len + 3 >= cap) return -1;
    len += snprintf(out + len, (size_t)(cap - len), "]}");
    return len;
}

int hb_block_is_controller(unsigned cod, const char *name)
{
    unsigned major = (cod >> 8) & 0x1F, minor = (cod >> 2) & 0x3F;
    if (major == 0x05 && ((minor & 0x0F) == 0x01 || (minor & 0x0F) == 0x02))
        return 1;                               /* peripheral: joystick / gamepad */
    if (name && (strstr(name, "Wireless Controller") || strstr(name, "DualSense") ||
                 strstr(name, "DUALSHOCK")))
        return 1;                               /* Sony DualSense / DS4 names */
    return 0;
}

int hb_block_auto(const unsigned char addr[6], unsigned cod, const char *name)
{
    char nm[HB_BLOCK_NAME];
    int i, r = 0;
    if (!addr || !hb_block_is_controller(cod, name)) return 0;
    clean_name(nm, name);
    pthread_mutex_lock(&mu);
    i = find(addr);
    if (i < 0)
        r = add_locked(addr, 1, nm);
    else if (nm[0] && !g_name[i][0]) {          /* name it once it is seen */
        snprintf(g_name[i], HB_BLOCK_NAME, "%s", nm);
        save_locked();
    }
    pthread_mutex_unlock(&mu);
    return r;
}

/* log.c - timestamped log lines, flushed immediately so nothing is lost if
 * the payload is killed. */
#include "log.h"
#include "util.h"

#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static FILE *log_fp;
static char log_path[256];        /* the open file, for rotation */
static long log_bytes;            /* its size so far */
static int log_defer;             /* defer rotation while streaming audio */
static volatile int file_lock;    /* log_line runs on several threads */

/* Last lines kept in memory so /api/diag can show them without file access. */
#define TAIL_CAP 6144
static char tail_buf[TAIL_CAP];
static unsigned tail_pos;            /* total bytes ever written */
static volatile int tail_lock;

static void tail_add(const char *s, size_t n)
{
    size_t i;
    while (__sync_lock_test_and_set(&tail_lock, 1)) { }
    for (i = 0; i < n; i++) tail_buf[(tail_pos + i) % TAIL_CAP] = s[i];
    tail_pos += (unsigned)n;
    __sync_lock_release(&tail_lock);
}

int log_tail(char *out, size_t cap)
{
    unsigned have, start, i, n;
    if (!out || !cap) return 0;
    while (__sync_lock_test_and_set(&tail_lock, 1)) { }
    have = tail_pos < TAIL_CAP ? tail_pos : TAIL_CAP;
    start = tail_pos - have;
    n = have < cap - 1 ? have : (unsigned)(cap - 1);
    start += have - n;
    for (i = 0; i < n; i++) out[i] = tail_buf[(start + i) % TAIL_CAP];
    out[n] = 0;
    __sync_lock_release(&tail_lock);
    /* start at a line boundary */
    if (have > n || tail_pos > TAIL_CAP) {
        char *nl = strchr(out, '\n');
        if (nl) { memmove(out, nl + 1, strlen(nl + 1) + 1); n = (unsigned)strlen(out); }
    }
    return (int)n;
}

/* hearbridge.log -> hearbridge.log.1 (the older .1 is replaced). */
static void rotate(const char *path)
{
    char old[sizeof log_path + 4];
    snprintf(old, sizeof old, "%s.1", path);
    unlink(old);
    (void)rename(path, old);
}

/* Caller holds file_lock and log_fp != NULL && log_path[0] != 0. */
static void rotate_locked(long t)
{
    FILE *f;
    fclose(log_fp);
    rotate(log_path);
    f = fopen(log_path, "a");
    log_fp = f;
    log_bytes = 0;
    if (f) {
        fprintf(f, "[%ld.%03ld] log: passed %ld KB, the earlier part is in %.200s.1\n",
                t / 1000, t % 1000, HB_LOG_MAX_BYTES / 1024, log_path);
        fflush(f);
    }
}

int log_open(const char *path)
{
    FILE *f;
    struct stat st;
    int rotated = 0;

    if (!path)
        return 0;
    if (stat(path, &st) == 0 && (long)st.st_size >= HB_LOG_MAX_BYTES) {
        rotate(path);
        rotated = 1;
    }
    f = fopen(path, "a");
    if (!f)
        return 0;
    log_close();
    while (__sync_lock_test_and_set(&file_lock, 1)) { }
    log_fp = f;
    snprintf(log_path, sizeof log_path, "%s", path);
    log_bytes = (!rotated && stat(path, &st) == 0) ? (long)st.st_size : 0;
    __sync_lock_release(&file_lock);
    if (rotated) log_line("log: the previous log passed %ld KB, kept as %s.1", HB_LOG_MAX_BYTES / 1024, path);
    return 1;
}

void log_close(void)
{
    while (__sync_lock_test_and_set(&file_lock, 1)) { }
    if (log_fp)
        fclose(log_fp);
    log_fp = NULL;
    log_path[0] = 0;
    log_bytes = 0;
    log_defer = 0;
    __sync_lock_release(&file_lock);
}

void log_defer_rotate(int defer)
{
    long t = defer ? 0 : now_ms();
    while (__sync_lock_test_and_set(&file_lock, 1)) { }
    log_defer = defer ? 1 : 0;
    if (!log_defer && log_fp && log_path[0] && log_bytes >= HB_LOG_MAX_BYTES)
        rotate_locked(t);
    __sync_lock_release(&file_lock);
}

int log_file_tail(const char *path, char *out, int cap)
{
    off_t end;
    int fd, n = 0, r;
    if (!out || cap <= 0) return 0;
    out[0] = 0;
    if (!path || (fd = open(path, O_RDONLY)) < 0) return 0;
    end = lseek(fd, 0, SEEK_END);
    if (end > 0 && lseek(fd, end > cap - 1 ? end - (cap - 1) : 0, SEEK_SET) >= 0)
        while (n < cap - 1 && (r = (int)read(fd, out + n, (size_t)(cap - 1 - n))) > 0) n += r;
    close(fd);
    out[n] = 0;
    return n;
}

void log_line(const char *fmt, ...)
{
    FILE *dst;
    long t = now_ms();
    char line[640];
    int w;
    va_list args;

    w = snprintf(line, sizeof line, "[%ld.%03ld] ", t / 1000, t % 1000);
    if (w < 0) w = 0;
    va_start(args, fmt);
    (void)vsnprintf(line + w, sizeof line - (size_t)w - 1, fmt, args);
    va_end(args);
    w = (int)strlen(line);
    line[w++] = '\n';
    line[w] = 0;
    while (__sync_lock_test_and_set(&file_lock, 1)) { }
    dst = log_fp ? log_fp : stderr;
    fputs(line, dst);
    fflush(dst);
    if (log_fp) {
        log_bytes += w;
        if (!log_defer && log_bytes >= HB_LOG_MAX_BYTES && log_path[0])
            rotate_locked(t);
    }
    __sync_lock_release(&file_lock);
    tail_add(line, (size_t)w);
}

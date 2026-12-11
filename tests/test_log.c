/* Host test for log rotation (review item 4). Built with a small cap. */
#include "log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int fails;
#define CHECK(c, m) do { if (c) printf("ok   %s\n", m); else { printf("FAIL %s\n", m); fails++; } } while (0)

static long fsize(const char *p) { struct stat st; return stat(p, &st) ? -1 : (long)st.st_size; }

int main(void)
{
    char dir[] = "/tmp/hb_log_XXXXXX", path[256], old[270], tail[64];
    int i;
    FILE *f;

    if (!mkdtemp(dir)) return 1;
    snprintf(path, sizeof path, "%s/hearbridge.log", dir);
    snprintf(old, sizeof old, "%s.1", path);

    /* A file already over the cap at start is kept as .1. */
    f = fopen(path, "w");
    for (i = 0; i < HB_LOG_MAX_BYTES / 9 + 10; i++) fputs("old line\n", f);   /* 9 bytes each */
    fclose(f);
    CHECK(log_open(path) == 1, "open");
    CHECK(fsize(old) > HB_LOG_MAX_BYTES && fsize(path) < 200, "at open: big file moved to .1, new file started");

    /* Running past the cap rotates again; the size stays bounded. */
    for (i = 0; i < 2000; i++) log_line("line %d of the running log, some text to fill it up", i);
    CHECK(fsize(path) < HB_LOG_MAX_BYTES + 200 && fsize(old) <= HB_LOG_MAX_BYTES + 200,
          "while running: file and .1 stay near the cap");
    CHECK(fsize(old) < HB_LOG_MAX_BYTES * 2, "while running: the first .1 was replaced (one old copy only)");
    log_close();

    CHECK(log_file_tail(path, tail, (int)sizeof tail) == 63 && strstr(tail, "1999") != NULL,
          "tail: last bytes read without the whole file");
    CHECK(log_file_tail("/nonexistent/x.log", tail, (int)sizeof tail) == 0 && tail[0] == 0, "tail: missing file");

    /* While streaming (deferred): log grows past the cap without rotating,
     * then rotates immediately once defer turns off. */
    CHECK(log_open(path) == 1, "reopen for deferred rotation test");
    log_defer_rotate(1);
    for (i = 0; i < 300; i++) log_line("deferred line %d while streaming audio", i);
    CHECK(fsize(path) > HB_LOG_MAX_BYTES * 2, "while deferred: log grows past cap without rotating");
    log_defer_rotate(0);
    CHECK(fsize(path) < 200 && fsize(old) > HB_LOG_MAX_BYTES * 2,
          "defer off: rotates immediately once streaming ends");
    log_close();

    unlink(path); unlink(old); rmdir(dir);
    if (fails) { printf("%d failure(s)\n", fails); return 1; }
    printf("ALL OK (0 failures)\n");
    return 0;
}

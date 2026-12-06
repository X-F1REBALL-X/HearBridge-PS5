/* takeover.c - see takeover.h. Developed by X-F1REBALL-X. */
#include "takeover.h"
#include "http.h"
#include "lock.h"
#include "log.h"
#include "util.h"

#include <sys/types.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/sysctl.h>
#include <netinet/in.h>

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/time.h>
#include <arpa/inet.h>

#include <ps5/kernel.h>

void hb_set_proc_name(const char *name)
{
    /* The PS5 kernel keeps the main thread's name in p_comm (klogsrv,
     * ftpsrv and the other payloads name themselves the same way). */
    if (syscall(SYS_thr_set_name, -1, name) != 0)
        log_line("proc: could not set the process name (errno %d)", errno);
}

/* The 20-byte name field ends with a NUL (memchr is not an allowed import). */
static int name_ok(const unsigned char *f)
{
    int i;
    for (i = 0; i < 20; i++) if (!f[i]) return 1;
    return 0;
}

long hb_find_pid(const char *name)
{
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0 };
    size_t sz = 0;
    unsigned char *buf, *p;
    long found = -1, self = (long)getpid();
    int rec = 0, matches = 0;
    static int warned;

    if (sysctl(mib, 4, NULL, &sz, NULL, 0) != 0 || !sz) return -1;
    sz += sz / 4;                       /* processes may start meanwhile */
    if (!(buf = malloc(sz))) return -1;
    if (sysctl(mib, 4, buf, &sz, NULL, 0) != 0) {
        free(buf);
        return -1;
    }
    /* kinfo_proc as the PS5 kernel lays it out (same offsets klogsrv
     * uses): ki_structsize at 0, ki_pid at 72, the thread name at 447.
     * Every record must have the same size, at least 467 bytes; anything
     * else means another layout, and nothing is matched (review 11). */
    for (p = buf; p + 447 + 20 <= buf + sz; ) {
        int len;
        long pid;
        memcpy(&len, p, sizeof len);
        if (!rec) rec = len;
        if (len < 467 || len != rec || p + len > buf + sz) {
            if (!warned) {
                log_line("proc: unexpected process record size %d (first %d), process list not used", len, rec);
                warned = 1;
            }
            found = -1;
            break;
        }
        pid = (long)*(pid_t *)(void *)(p + 72);
        if (pid > 0 && pid != self && name_ok(p + 447) && !strncmp((const char *)p + 447, name, 19)) {
            if (found < 0) found = pid;
            matches++;
        }
        p += len;
    }
    if (matches > 1)
        log_line("proc: %d processes named %s, using pid %ld", matches, name, found);
    free(buf);
    return found;
}

int hb_wait_pid_gone(long pid, int ms)
{
    int t;
    if (pid <= 1) return 1;
    for (t = 0; t <= ms; t += 100) {
        if (kill((pid_t)pid, 0) != 0 && errno == ESRCH) return 1;
        usleep(100 * 1000);
    }
    return 0;
}

static void touch(const char *path)
{
    int fd = open(path, O_WRONLY | O_CREAT, 0644);
    if (fd >= 0) close(fd);
}

/* Stop file + SIGTERM, SIGKILL after graceful_ms. */
static void stop_pid(long pid, const char *stop_path, int graceful_ms)
{
    touch(stop_path);
    kill((pid_t)pid, SIGTERM);
    if (!hb_wait_pid_gone(pid, graceful_ms)) {
        log_line("takeover: pid %ld still running after %d ms - SIGKILL", pid, graceful_ms);
        kill((pid_t)pid, SIGKILL);
        (void)hb_wait_pid_gone(pid, 3000);
    }
    unlink(stop_path);
}

/* connect() was not imported by 1.0.2: looked up at run time (an import
 * that does not bind would end the payload silently, see check_imports.sh). */
typedef int (*connect_fn)(int, const struct sockaddr *, socklen_t);

static connect_fn sym_connect(void)
{
    static const char *const libs[] = { "libkernel_web.sprx", "libkernel.sprx",
                                        "libkernel_sys.sprx", "libSceLibcInternal.sprx" };
    static connect_fn fn;
    static int tried;
    size_t i;
    if (fn || tried) return fn;
    tried = 1;
    for (i = 0; i < sizeof libs / sizeof libs[0] && !fn; i++) {
        uint32_t h = 0;
        if (kernel_dynlib_handle(-1, libs[i], &h) != 0 || !h) continue;
        fn = (connect_fn)kernel_dynlib_dlsym(-1, h, "connect");
    }
    if (!fn) log_line("takeover: connect() not found, page ports cannot be checked");
    return fn;
}

int hb_page_is_ours(int port)
{
    static const char req[] = "GET /ping HTTP/1.0\r\nHost: 127.0.0.1\r\n\r\n";
    connect_fn con = sym_connect();
    struct sockaddr_in a;
    struct timeval tv = { 1, 0 };
    char buf[512];
    int s, got = 0, n;

    if (!con) return 0;
    if ((s = socket(AF_INET, SOCK_STREAM, 0)) < 0) return 0;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((unsigned short)port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (con(s, (struct sockaddr *)&a, sizeof a) == 0 &&
        send(s, req, sizeof req - 1, 0) == (ssize_t)(sizeof req - 1)) {
        while (got < (int)sizeof buf - 1 && (n = (int)recv(s, buf + got, sizeof buf - 1 - (size_t)got, 0)) > 0)
            got += n;
    }
    close(s);
    buf[got] = 0;
    /* Every HearBridge page since 1.0 answers /ping with this body. */
    return got > 0 && strstr(buf, "hb-ok") != NULL;
}

/* 1 = something listens on the port. */
static int port_busy(int port)
{
    struct sockaddr_in a;
    int one = 1, busy = 0;
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return 0;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((unsigned short)port);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(s, (struct sockaddr *)&a, sizeof a) != 0) busy = errno == EADDRINUSE;
    close(s);
    return busy;
}

/* pid in our lock file ("<pid> <boot> [F]"), 0 if none. Only HearBridge
 * writes that file, so a live pid there is an older copy of us. */
static long lock_pid(const char *lock_path)
{
    char b[64];
    long pid = 0, when = 0, boot = lock_boot_time();
    int fd, n;
    if (!lock_path || (fd = open(lock_path, O_RDONLY)) < 0) return 0;
    n = (int)read(fd, b, sizeof b - 1);
    close(fd);
    if (n <= 0) return 0;
    b[n] = 0;
    if (sscanf(b, "%ld %ld", &pid, &when) < 1 || pid <= 1 || pid == (long)getpid()) return 0;
    if (boot && when && when != boot) return 0;    /* written in an earlier boot: pid reused */
    if (kill((pid_t)pid, 0) != 0 && errno != EPERM) return 0;
    return pid;
}

/* An older HearBridge, confirmed by something only HearBridge has: the pid
 * in our lock file, or a process with our own name while one of our page
 * ports answers like HearBridge. Never by a generic name such as
 * payload.elf, which other payloads carry too. 0 = none confirmed. */
static long confirmed_pid(const char *lock_path, int page_ours)
{
    long lp = lock_pid(lock_path), np = hb_find_pid(HB_PROC_NAME);
    if (lp > 1) return lp;
    if (np > 1 && page_ours) return np;
    if (np > 1)
        log_line("takeover: a %s (pid %ld) is listed but not confirmed as HearBridge, left alone",
                 HB_PROC_NAME, np);
    return 0;
}

int hb_port_takeover(int port, const char *stop_path, const char *lock_path, int ms)
{
    int t;
    long pid;
    if (!port_busy(port)) return 0;
    if (!hb_page_is_ours(port)) {
        log_line("takeover: port %d is used by another app (no HearBridge answer), left alone", port);
        return -1;
    }
    log_line("takeover: port %d is an older HearBridge page - asking it to stop", port);
    touch(stop_path);
    pid = confirmed_pid(lock_path, 1);
    if (pid > 1) kill((pid_t)pid, SIGTERM);
    for (t = 0; t < ms; t += 250) {
        usleep(250 * 1000);
        if (!port_busy(port)) {
            unlink(stop_path);
            log_line("takeover: port %d free after %d ms", port, t + 250);
            usleep(500 * 1000);      /* its Bluetooth teardown runs before the page closes */
            return 1;
        }
        /* Halfway: escalate so a copy blocked in USB still dies. */
        if (t + 250 >= ms / 2 && pid > 1) {
            log_line("takeover: pid %ld did not stop - SIGKILL", pid);
            kill((pid_t)pid, SIGKILL);
            pid = 0;
        }
    }
    unlink(stop_path);
    log_line("takeover: port %d still held after %d ms (an old copy with no confirmed pid?)", port, ms);
    return -1;
}

void hb_force_replace(const char *stop_path, const char *lock_path)
{
    int p, ours = 0;
    long pid;
    for (p = http_base_port(); p < http_base_port() + HB_HTTP_PORTS && !ours; p++)
        ours = port_busy(p) && hb_page_is_ours(p);
    pid = confirmed_pid(lock_path, ours);
    if (pid > 1) {
        log_line("takeover: older HearBridge pid %ld - asking it to stop", pid);
        stop_pid(pid, stop_path, 4000);
    }
    /* Our own page ports only. 1.4.0 and older used 8090..8095; 8090 may
     * belong to ps5-tailscale (#41), and only a port that answers like
     * HearBridge is ever touched. */
    for (p = http_base_port(); p < http_base_port() + HB_HTTP_PORTS; p++)
        (void)hb_port_takeover(p, stop_path, lock_path, p == http_base_port() ? 8000 : 1500);
}

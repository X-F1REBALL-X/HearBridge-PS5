/* Host test for the Log: each line keeps the time it was logged, and the
 * status sends its age in seconds next to the text.
 * Developed by X-F1REBALL-X. */
#include "ctl.h"

#include <stdio.h>
#include <string.h>

static int fails;
static void check(int ok, const char *what)
{
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) fails++;
}

static hb_ctl c;

static const char *ages(long now)
{
    static char b[HB_EVENT_N * 12 + 4];
    if (ctl_event_ages_locked(&c, now, b, (int)sizeof b) < 0) strcpy(b, "(error)");
    return b;
}

int main(void)
{
    long t0, now;
    int i;
    char line[32], big[HB_EVENT_N * 12 + 4];

    ctl_init(&c, "test");
    check(!strcmp(ages(ctl_mono_s()), "[]"), "no lines: empty ages");

    ctl_event_locked(&c, "Connected securely");
    t0 = c.event_t[0];
    check(t0 > 0 && t0 <= ctl_mono_s(), "a line is stamped with the monotonic clock");

    /* ages are measured from the time asked for, oldest first */
    c.event_t[0] = 1000;
    ctl_event_locked(&c, "Night mode on");
    c.event_t[1] = 1090;
    check(!strcmp(ages(1100), "[100,10]"), "ages in seconds, oldest first, same order as events");
    check(!strcmp(ages(900), "[0,0]"), "a time in the future counts as 0 s, never negative");

    /* a repeat of the last line is not added again, but shows when it last happened */
    c.event_t[1] = 500;
    ctl_event_locked(&c, "Night mode on");
    check(c.event_n == 2 && c.event_t[1] >= t0, "a repeated line is not added again; its time moves on");

    /* the oldest line drops off when full; times move with their lines */
    ctl_init(&c, "test");
    for (i = 0; i < HB_EVENT_N + 3; i++) {
        snprintf(line, sizeof line, "event %d", i);
        ctl_event_locked(&c, line);
        c.event_t[c.event_n - 1] = 2000 + i;
    }
    now = 2000 + HB_EVENT_N + 3;
    check(c.event_n == HB_EVENT_N && !strcmp(c.events[0], "event 3") && c.event_t[0] == 2003,
          "full log: oldest line dropped, its time with it");
    snprintf(line, sizeof line, "[%ld,", now - 2003);
    check(!strncmp(ages(now), line, strlen(line)) && strstr(ages(now), ",1]") != NULL,
          "full log: first age is the oldest kept line, last is the newest");

    /* the buffer the status uses fits the largest ages */
    for (i = 0; i < HB_EVENT_N; i++) c.event_t[i] = 0;
    check(ctl_event_ages_locked(&c, 2147483647L, big, (int)sizeof big) > 0, "status buffer fits 14 ten-digit ages");
    check(ctl_event_ages_locked(&c, 2147483647L, big, 20) == -1, "too small a buffer is refused, not overrun");

    printf("%s\n", fails ? "FAILED" : "ALL OK (0 failures)");
    return fails ? 1 : 0;
}

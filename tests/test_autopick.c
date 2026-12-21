/* Developed by X-F1REBALL-X. Host test for autopick.c. */
#include "autopick.h"

#include <stdio.h>
#include <string.h>

static int fails, checks;
#define CHECK(c, msg) do { checks++; if (c) printf("ok   %s\n", msg); \
    else { fails++; printf("FAIL %s\n", msg); } } while (0)

int main(void)
{
    hb_ap_dev d[4];
    int cur = 0, a, b, c, e;

    memset(d, 0, sizeof d);
    d[0].ok = d[1].ok = d[2].ok = 1;              /* 3 saved, newest first */
    a = hb_autopick_next(d, 3, &cur);
    b = hb_autopick_next(d, 3, &cur);
    c = hb_autopick_next(d, 3, &cur);
    e = hb_autopick_next(d, 3, &cur);
    CHECK(a == 0 && b == 1 && c == 2 && e == 0, "round robin starts at the newest and wraps");
    CHECK(hb_autopick_count(d, 3) == 3, "count: 3 eligible");

    cur = 0;
    d[0].held = 1;                                 /* disconnected by hand */
    a = hb_autopick_next(d, 3, &cur);
    b = hb_autopick_next(d, 3, &cur);
    c = hb_autopick_next(d, 3, &cur);
    CHECK(a == 1 && b == 2 && c == 1, "held device is skipped");
    CHECK(hb_autopick_count(d, 3) == 2, "count: held not counted");

    cur = 0;
    d[0].held = 0; d[1].blocked = 1; d[2].settling = 1;
    a = hb_autopick_next(d, 3, &cur);
    b = hb_autopick_next(d, 3, &cur);
    CHECK(a == 0 && b == 0, "blocked and case-settling devices are skipped");

    memset(d, 0, sizeof d);
    d[0].ok = 0; d[1].ok = 1;
    cur = 0;
    CHECK(hb_autopick_next(d, 2, &cur) == 1, "no link key: skipped");

    memset(d, 0, sizeof d);
    cur = 0;
    CHECK(hb_autopick_next(d, 4, &cur) == -1 && hb_autopick_count(d, 4) == 0, "none eligible: -1");
    cur = 7;
    d[0].ok = 1;
    CHECK(hb_autopick_next(d, 1, &cur) == 0, "cursor out of range restarts at 0");
    CHECK(hb_autopick_next(NULL, 0, &cur) == -1, "empty list: -1");

    CHECK(hb_autopick_slow_ok(1, 1, 0), "slow pages: USB adapter, setting on");
    CHECK(!hb_autopick_slow_ok(1, 0, 0), "slow pages: never on the console chip");
    CHECK(!hb_autopick_slow_ok(0, 1, 0), "slow pages: not with auto-connect off");
    CHECK(!hb_autopick_slow_ok(1, 1, 1), "slow pages: not after a manual Disconnect");

    printf("%s (%d checks, %d failures)\n", fails ? "FAILED" : "ALL OK", checks, fails);
    return fails ? 1 : 0;
}

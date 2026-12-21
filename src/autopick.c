/* Developed by X-F1REBALL-X. See autopick.h. */
#include "autopick.h"

static int eligible(const hb_ap_dev *d)
{
    return d->ok && !d->held && !d->blocked && !d->settling;
}

int hb_autopick_next(const hb_ap_dev *d, int n, int *cursor)
{
    int k, start;
    if (!d || n <= 0 || !cursor) return -1;
    start = *cursor;
    if (start < 0 || start >= n) start = 0;
    for (k = 0; k < n; k++) {
        int i = (start + k) % n;
        if (eligible(&d[i])) {
            *cursor = (i + 1) % n;
            return i;
        }
    }
    return -1;
}

int hb_autopick_count(const hb_ap_dev *d, int n)
{
    int i, c = 0;
    for (i = 0; d && i < n; i++)
        c += eligible(&d[i]);
    return c;
}

int hb_autopick_slow_ok(int setting_on, int external, int paused)
{
    return setting_on && external && !paused;
}

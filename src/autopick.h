/* Developed by X-F1REBALL-X. Which saved device the idle loop pages next,
 * pure (tests/test_autopick.c).
 *  - Round robin over the saved list (newest first), so a speaker or an
 *    older headset that is switched on gets found too, not only the last.
 *  - Skipped: held (disconnected by hand / just switched away), blocked,
 *    in case settle, no link key.
 *  - After the first background pages / the 10 min window: one slow page
 *    a minute, USB adapter with auto-connect on only (the console chip
 *    keeps to listening, its pages hurt the DualSense). */
#ifndef HB_AUTOPICK_H
#define HB_AUTOPICK_H

#define HB_AP_SLOW_MS 60000

typedef struct {
    int ok;        /* address + link key */
    int held;
    int blocked;
    int settling;
} hb_ap_dev;

/* Next eligible index at or after *cursor (wrapping); *cursor moves past
 * it. -1 when none is eligible. */
int hb_autopick_next(const hb_ap_dev *d, int n, int *cursor);

/* Number of eligible devices (for the "2/3" in the log). */
int hb_autopick_count(const hb_ap_dev *d, int n);

/* Slow paging allowed now: auto-connect setting on, USB adapter, not paused. */
int hb_autopick_slow_ok(int setting_on, int external, int paused);

#endif

/* Is a capture buffer float32 or int16? */
#ifndef CAPFMT_H
#define CAPFMT_H

#include <stdint.h>

#define CAPFMT_MIN_WORDS 64

typedef struct {
    int bad;    /* words that can't be float audio: NaN, infinite, 2.0 and up */
    int good;   /* words that look like float audio */
    int quiet;  /* non-zero, but far below anything audible as a float */
} capfmt_count;

/* Adds a buffer's words to the count. Near-silent float audio (1e-37 and the like, seen when a stream
 * starts in a quiet moment) says nothing about the format, so it is counted apart from the evidence.
 * Int16 audio always gives bad words: a negative sample from -1 to -16384 in the high half does. */
static inline void capfmt_add(capfmt_count *c, const uint32_t *w, int n)
{
    int k;
    for (k = 0; k < n; k++) {
        uint32_t e = (w[k] >> 23) & 0xFF;
        if (!(w[k] & 0x7FFFFFFFu)) continue;
        if (e > 0x7F) c->bad++;
        else if (e < 0x50) c->quiet++;
        else c->good++;
    }
}

/* -1 = not enough sound yet, 0 = float32, 1 = int16 */
static inline int capfmt_decide(const capfmt_count *c)
{
    int n = c->bad + c->good;
    if (n < CAPFMT_MIN_WORDS) return -1;
    return c->bad * 4 > n;
}

#endif

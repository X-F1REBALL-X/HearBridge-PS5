/* Capture format guess: float32 or int16, and no guess from near-silence. */
#include "capfmt.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

static int fails;
static void check(int ok, const char *what) { printf("%s %s\n", ok ? "ok  " : "FAIL", what); fails += !ok; }

static int floats(double amp, capfmt_count *c)
{
    float b[2048]; uint32_t w[2048]; int i;
    for (i = 0; i < 2048; i++) b[i] = (float)(amp * sin(i / 2 * 0.0576));
    memcpy(w, b, sizeof w);
    capfmt_add(c, w, 2048);
    return capfmt_decide(c);
}
static int shorts(double amp, capfmt_count *c)
{
    int16_t b[4096]; uint32_t w[2048]; int i;
    for (i = 0; i < 4096; i++) b[i] = (int16_t)(amp * sin(i / 2 * 0.0576));
    memcpy(w, b, sizeof w);
    capfmt_add(c, w, 2048);
    return capfmt_decide(c);
}

int main(void)
{
    /* The first bytes of a PS5 Slim (13.60) stream that was taken for int16 and played as static. */
    static const unsigned char seen[8] = {0x82, 0xa3, 0x8b, 0x82, 0x58, 0x68, 0xbe, 0x82};
    uint32_t w[2048];
    capfmt_count c = {0, 0, 0}, z = {0, 0, 0};
    int i;
    static const double f[] = {1.0, 0.1, 1e-3, 2e-5, 1e-8}, s[] = {32767, 8000, 500, 20, 3};
    for (i = 0; i < 1024; i++) memcpy(w + i * 2, seen, 8);
    capfmt_add(&c, w, 2048);
    check(capfmt_decide(&c) == -1, "near-silent float start: no guess yet");
    check(floats(0.05, &c) == 0, "then real sound: float32");
    memset(w, 0, sizeof w);
    w[3] = 0x80000000u;
    capfmt_add(&z, w, 2048);
    check(capfmt_decide(&z) == -1, "digital silence: no guess");
    for (i = 0; i < 5; i++) {
        capfmt_count a = {0, 0, 0}, b = {0, 0, 0};
        char t[64];
        snprintf(t, sizeof t, "float32 at %g", f[i]), check(floats(f[i], &a) == 0, t);
        snprintf(t, sizeof t, "int16 at %g", s[i]), check(shorts(s[i], &b) == 1, t);
    }
    return fails != 0;
}

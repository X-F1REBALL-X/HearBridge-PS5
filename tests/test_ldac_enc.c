/* Host test for the libldac adapter: bitrates, frame packing and steps. */
#include "ldac_enc.h"
#include "ldac.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int failures;

#define CHECK(cond, ...) do { \
    if (!(cond)) { \
        printf("FAIL %s:%d: ", __FILE__, __LINE__); \
        printf(__VA_ARGS__); \
        printf("\n"); \
        failures++; \
    } \
} while (0)

static int run(int step, int expect_frames, int expect_kbps)
{
    hb_ldac_enc *e = hb_ldac_open(679, step, 48000);
    int16_t pcm[1024 * 2];
    unsigned char pkt[2048];
    long bytes = 0, frames = 0, pkts = 0;
    int bad_size = 0, bad_frames = 0, i, k;

    if (!e) { printf("FAIL open step %d\n", step); failures++; return 0; }
    for (i = 0; i < 200; i++) {
        for (k = 0; k < 1024; k++) {
            double v = 0.5 * sin((i * 1024 + k) * 2 * 3.14159265358979 * 1000 / 48000);
            pcm[k * 2] = pcm[k * 2 + 1] = (int16_t)(v * 32767);
        }
        {
            int off = 0;
            while (off < 1024) {
                int used = 0, fn = 0, n;
                n = hb_ldac_encode(e, pcm + off * 2, 1024 - off, &used,
                                   pkt, sizeof pkt, &fn);
                if (n < 0) { printf("FAIL encode step %d\n", step); failures++; hb_ldac_close(e); return 0; }
                off += used;
                if (n > 0) {
                    if (n != 660) bad_size++;
                    if (fn != expect_frames) bad_frames++;
                    bytes += n;
                    frames += fn;
                    pkts++;
                }
                if (used == 0) break;
            }
        }
    }
    printf("step %2d: %ld packets, %ld frames, %.1f kbps, %ld bytes/packet\n",
           step, pkts, frames,
           frames ? bytes * 8.0 * 48000 / ((double)frames * 128) / 1000.0 : 0,
           pkts ? bytes / pkts : 0);
    CHECK(pkts > 0, "step %d produced no packets", step);
    CHECK(!bad_size, "step %d: %d packets not 660 bytes", step, bad_size);
    CHECK(!bad_frames, "step %d: %d packets with != %d frames", step, bad_frames, expect_frames);
    CHECK(hb_ldac_kbps_now(e) == expect_kbps, "step %d: bitrate %d, want %d",
          step, hb_ldac_kbps_now(e), expect_kbps);
    CHECK(hb_ldac_set_step(e, 14) == 0, "set step 14");
    CHECK(hb_ldac_current_step(e) == 14, "current step %d", hb_ldac_current_step(e));
    hb_ldac_close(e);
    return 1;
}

int main(void)
{
    CHECK(!hb_ldac_open(672, 2, 48000), "accepted media MTU 672");
    CHECK(!hb_ldac_open(679, 2, 44100), "accepted 44.1 kHz");

    run(2, 2, 990);
    run(3, 3, 660);
    run(6, 6, 330);

    if (failures) {
        printf("ldac enc: %d failure(s)\n", failures);
        return 1;
    }
    printf("ok   ldac encoder: 990/660/330 kbps, 660-byte 2/3/6-frame packets\n");
    return 0;
}

/* uaudio_tap.h - capture the USB headset stream (uaudio0) straight from
 * the kernel sound buffer.
 *
 * When a USB audio device is the console's output (an ESP32-S3 sink or a
 * USB headset), the system renders the full mix there, Tempest 3D
 * included. This reads that stream from the pcm channel's soft buffer
 * (struct snd_dbuf) by following its monotonic byte counter. Read-only:
 * kernel_copyout with a page-table check on every page, no kernel writes.
 * Developed by X-F1REBALL-X. */
#ifndef HEARBRIDGE_UAUDIO_TAP_H
#define HEARBRIDGE_UAUDIO_TAP_H

#include <stdint.h>

typedef struct uaudio_tap uaudio_tap;

/* NULL when there is no uaudio0, its buffer does not look like 48 kHz
 * s16 stereo, or the stream is not running. */
uaudio_tap *uaudio_tap_open(void);

/* Quiet look for uaudio0 and its bufsoft, no waiting and nothing logged.
 * 1 = found (*db = bufsoft, *total = its byte counter), 0 = not there. */
int uaudio_tap_probe(uint64_t *db, uint64_t *total);
void        uaudio_tap_close(uaudio_tap *t);

/* Same contract as avcap2_session_read_s16: frames read (>0), 0 when
 * nothing arrived within ~40 ms, -1 when the device is gone or stopped
 * (the caller should switch to another capture). */
int uaudio_tap_read_s16(uaudio_tap *t, int16_t *out, int max_frames,
                        float *peak_abs);

#endif

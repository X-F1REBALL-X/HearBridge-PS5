/* log.h - line-oriented diagnostics. Lines go to the file given to
 * log_open(), or to stderr when no file is open. */
#ifndef HEARBRIDGE_LOG_H
#define HEARBRIDGE_LOG_H

#include <stddef.h>

/* printf-style; a newline is appended. */
void log_line(const char *format, ...) __attribute__((format(printf, 1, 2)));

/* Size cap of the log file. Past it the file is renamed to <file>.1 (one
 * old copy kept, the copy before it is dropped) and a new file is started,
 * at open and while running. */
#ifndef HB_LOG_MAX_BYTES
#define HB_LOG_MAX_BYTES (2L * 1024 * 1024)
#endif

/* Returns 1 if `file` was opened for appending. */
int  log_open(const char *file);

/* The last cap-1 bytes of a file (no full read), NUL-terminated. Length. */
int  log_file_tail(const char *path, char *out, int cap);
void log_close(void);

/* Defer size-based rotation while streaming so unlink/rename never stalls
 * the real-time audio loop. Turning defer off rotates immediately if the
 * log already passed HB_LOG_MAX_BYTES. */
void log_defer_rotate(int defer);

/* The last few KB of log lines (kept in memory), oldest first, whole lines.
 * Returns the length written; out is always NUL-terminated when cap > 0. */
int  log_tail(char *out, size_t cap);

#endif

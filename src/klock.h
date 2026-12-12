/* klock.h - one lock for every kernel_* call that goes through the SDK's
 * shared read/write primitive. The SDK keeps a single pipe for
 * kernel_copyout and friends, so two threads calling it at once can make
 * either call fail. Not recursive: never call these while holding it.
 * Developed by X-F1REBALL-X. */
#ifndef HEARBRIDGE_KLOCK_H
#define HEARBRIDGE_KLOCK_H

void hb_klock(void);
void hb_kunlock(void);

#endif

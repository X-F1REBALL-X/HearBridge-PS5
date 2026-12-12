/* Developed by X-F1REBALL-X. See klock.h. */
#include "klock.h"

#include <pthread.h>

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

void hb_klock(void)
{
    pthread_mutex_lock(&g_lock);
}

void hb_kunlock(void)
{
    pthread_mutex_unlock(&g_lock);
}

/* uninstall.c - pure parts of "Remove HearBridge", see uninstall.h. */
#include "uninstall.h"

#include <string.h>

static int lower(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }

int hb_un_is_our_elf(const char *name)
{
    static const char want[] = "hearbridge";
    size_t n, i, k;
    if (!name) return 0;
    n = strlen(name);
    if (n < 4 || lower(name[n - 4]) != '.' || lower(name[n - 3]) != 'e' ||
        lower(name[n - 2]) != 'l' || lower(name[n - 1]) != 'f')
        return 0;
    for (i = 0; i + sizeof want - 1 <= n; i++) {
        for (k = 0; want[k] && lower(name[i + k]) == want[k]; k++) ;
        if (!want[k]) return 1;
    }
    return 0;
}

int hb_un_reenable(long last, long now)
{
    return last > 0 && now >= last && now - last <= HB_UN_REENABLE_S;
}

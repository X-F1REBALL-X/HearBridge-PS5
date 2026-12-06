/* Host test for the pure parts of Remove HearBridge (#60). */
#include "uninstall.h"

#include <stdio.h>

static int fails;
#define CHECK(c, m) do { if (c) printf("ok   %s\n", m); else { printf("FAIL %s\n", m); fails++; } } while (0)

int main(void)
{
    CHECK(hb_un_is_our_elf("HearBridge-PS5-1.4.3.elf"), "release name");
    CHECK(hb_un_is_our_elf("hearbridge.ELF") && hb_un_is_our_elf("my_HEARBRIDGE_test.elf"), "any case");
    CHECK(!hb_un_is_our_elf("HearBridge-PS5-1.4.3.elf.disabled"), "already disabled copy left alone");
    CHECK(!hb_un_is_our_elf("kstuff.elf") && !hb_un_is_our_elf("hearbridge.txt") && !hb_un_is_our_elf(".elf") &&
          !hb_un_is_our_elf(NULL), "other files left alone");
    CHECK(!hb_un_reenable(0, 1000), "first start after remove stays quiet");
    CHECK(hb_un_reenable(1000, 1000 + HB_UN_REENABLE_S), "second start within the window turns it back on");
    CHECK(!hb_un_reenable(1000, 1000 + HB_UN_REENABLE_S + 1), "next boot is too late: stays quiet");
    CHECK(!hb_un_reenable(2000, 1000), "clock went back: stays quiet");
    if (fails) { printf("%d failure(s)\n", fails); return 1; }
    printf("ALL OK (0 failures)\n");
    return 0;
}

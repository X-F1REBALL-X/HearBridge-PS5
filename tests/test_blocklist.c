/* Host test for the blocklist (#34): names for blocked devices, the file
 * format (old files without names still load), rename, JSON escaping.
 * Developed by X-F1REBALL-X. */
#include "blocklist.h"

#include <stdio.h>
#include <string.h>

static int fails;
static void check(int ok, const char *what)
{
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) fails++;
}

static const char *path = "/tmp/hb_test_blocked.txt";

static void write_file(const char *text)
{
    FILE *f = fopen(path, "w");
    fputs(text, f);
    fclose(f);
}

static void read_file(char *buf, int cap)
{
    FILE *f = fopen(path, "r");
    int n = f ? (int)fread(buf, 1, (size_t)cap - 1, f) : 0;
    if (f) fclose(f);
    buf[n > 0 ? n : 0] = 0;
}

static const char *json(void)
{
    static char j[4096];
    if (hb_block_json(j, (int)sizeof j) < 0) strcpy(j, "(error)");
    return j;
}

int main(void)
{
    unsigned char a[6], b[6], c[6], d[6];
    char f[1024];

    hb_block_parse("AA:BB:CC:DD:EE:01", a);
    hb_block_parse("AA:BB:CC:DD:EE:02", b);
    hb_block_parse("AA:BB:CC:DD:EE:03", c);
    hb_block_parse("AA:BB:CC:DD:EE:04", d);

    /* a file written before names existed */
    write_file("AA:BB:CC:DD:EE:01 manual\nAA:BB:CC:DD:EE:02 auto\nAA:BB:CC:DD:EE:03 allow\n");
    check(hb_block_load(path) == 3, "old file without names loads");
    check(hb_block_has(a) && hb_block_has(b) && !hb_block_has(c), "old file: kinds kept (manual, auto blocked; allow not)");
    check(strstr(json(), "{\"addr\":\"AA:BB:CC:DD:EE:01\",\"auto\":0,\"name\":\"\"}") != NULL &&
          strstr(json(), "{\"addr\":\"AA:BB:CC:DD:EE:02\",\"auto\":1,\"name\":\"\"}") != NULL &&
          strstr(json(), "EE:03") == NULL, "default is no name; allowed entries stay hidden");

    /* rename and the file it writes */
    check(hb_block_rename(a, "Living room pad"), "rename a blocked device");
    read_file(f, sizeof f);
    check(strstr(f, "AA:BB:CC:DD:EE:01 manual Living room pad\n") != NULL, "file: name after the kind");
    check(strstr(f, "AA:BB:CC:DD:EE:02 auto\n") != NULL, "file: no name, no trailing space");
    check(strstr(json(), "\"name\":\"Living room pad\"") != NULL, "json: the name");
    check(hb_block_load(path) == 3 && strstr(json(), "\"name\":\"Living room pad\"") != NULL, "name survives a reload");
    check(!hb_block_rename(d, "x"), "renaming an address that is not listed fails");
    check(hb_block_rename(a, "") && strstr(json(), "{\"addr\":\"AA:BB:CC:DD:EE:01\",\"auto\":0,\"name\":\"\"}") != NULL,
          "empty name clears it");

    /* a name that contains a kind word must not change the kind on reload */
    hb_block_rename(a, "my auto pad");
    hb_block_rename(b, "allow me");
    hb_block_load(path);
    check(strstr(json(), "{\"addr\":\"AA:BB:CC:DD:EE:01\",\"auto\":0,\"name\":\"my auto pad\"}") != NULL &&
          strstr(json(), "{\"addr\":\"AA:BB:CC:DD:EE:02\",\"auto\":1,\"name\":\"allow me\"}") != NULL,
          "kind is the word after the address, not any match in the name");

    /* cleaning */
    hb_block_rename(a, "  bad\nname\r\t\"q\" back\\slash  ");
    check(strstr(json(), "\"name\":\"badname\\\"q\\\" back\\\\slash\"") != NULL, "control characters dropped, spaces trimmed, quotes escaped");
    hb_block_load(path);
    check(strstr(json(), "\"name\":\"badname\\\"q\\\" back\\\\slash\"") != NULL && hb_block_has(c) == 0,
          "a cleaned name stays one line in the file");
    {
        char longn[200];
        memset(longn, 'x', 62);
        strcpy(longn + 62, "\xc3\xa9tail");        /* 2-byte character across the limit */
        hb_block_rename(a, longn);
        check(strstr(json(), "\"name\":\"xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx\"") != NULL,
              "long name cut at 63 bytes, never inside a UTF-8 character");
    }

    /* add with a name, add again without one keeps it */
    check(hb_block_add_named(d, "Kid's headset") && strstr(json(), "\"name\":\"Kid's headset\"") != NULL, "block with a name");
    check(hb_block_add(d) && strstr(json(), "\"name\":\"Kid's headset\"") != NULL, "blocking again without a name keeps it");
    check(hb_block_remove(d) && strstr(json(), "EE:04") == NULL, "unblock a manual entry removes it");

    /* auto-blocked controllers take the name they were seen with */
    write_file("");
    hb_block_load(path);
    check(hb_block_auto(a, 0x002508, "DualSense Wireless Controller") == 1 &&
          strstr(json(), "{\"addr\":\"AA:BB:CC:DD:EE:01\",\"auto\":1,\"name\":\"DualSense Wireless Controller\"}") != NULL,
          "auto-block keeps the controller name");
    check(hb_block_auto(b, 0x002508, NULL) == 1 && strstr(json(), "{\"addr\":\"AA:BB:CC:DD:EE:02\",\"auto\":1,\"name\":\"\"}") != NULL,
          "auto-block without a name: no name");
    check(hb_block_auto(b, 0x002508, "Wireless Controller") == 0 &&
          strstr(json(), "{\"addr\":\"AA:BB:CC:DD:EE:02\",\"auto\":1,\"name\":\"Wireless Controller\"}") != NULL,
          "a name seen later fills in an entry that has none");
    hb_block_rename(b, "Player 2");
    hb_block_auto(b, 0x002508, "Wireless Controller");
    check(strstr(json(), "\"name\":\"Player 2\"") != NULL, "a name the user gave is never replaced by the seen one");
    check(hb_block_remove(b) && !hb_block_has(b) && strstr(json(), "EE:02") == NULL, "unblocked auto entry hidden (allowed)");
    hb_block_load(path);
    check(!hb_block_has(b) && hb_block_auto(b, 0x002508, "Wireless Controller") == 0, "allowed entry is never auto-blocked again");

    /* JSON fits a full list of long, fully escaped names */
    write_file("");
    hb_block_load(path);
    {
        char q[64];
        int i;
        unsigned char x[6];
        memset(q, '"', 63);
        q[63] = 0;
        for (i = 0; i < HB_BLOCK_MAX; i++) {
            char s[24];
            snprintf(s, sizeof s, "11:22:33:44:55:%02X", i);
            hb_block_parse(s, x);
            hb_block_add_named(x, q);
        }
        {
            char big[HB_BLOCK_MAX * (64 + 2 * HB_BLOCK_NAME) + 32];
            int n = hb_block_json(big, (int)sizeof big), cnt = 0;
            const char *p = big;
            while ((p = strstr(p, "\"addr\"")) != NULL) { cnt++; p++; }
            check(n > 0 && cnt == HB_BLOCK_MAX && big[n - 1] == '}', "a full list of long quoted names fits the page buffer");
        }
    }
    remove(path);
    printf("%s\n", fails ? "FAILED" : "ALL OK (0 failures)");
    return fails ? 1 : 0;
}

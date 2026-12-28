/* Host tests for the Realtek firmware container parser and fragmenter. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "btchip.h"
#include "hci.h"
#include "hci_cmd.h"
#include "host_bdaddr.h"
#include "realtek_fw.h"

static int failures;
#define CHECK(c, ...) do { if (!(c)) { failures++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static void put_le16(unsigned char *p, unsigned v)
{
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
}

static void put_le32(unsigned char *p, unsigned v)
{
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16);
    p[3] = (unsigned char)(v >> 24);
}

/* The version instruction (opcode 0, length 1, the project id as data) and the
 * extension signature that ends every Realtek container. */
static size_t put_extension(unsigned char *p, unsigned project)
{
    p[0] = (unsigned char)project;
    p[1] = 1;
    p[2] = 0;
    p[3] = 0x51;
    p[4] = 0x04;
    p[5] = 0xfd;
    p[6] = 0x77;
    return 7;
}

static void test_identity(void)
{
    unsigned char cc[16];
    hb_chip_identity id;

    memset(cc, 0, sizeof cc);
    cc[0] = 0x0e; cc[1] = 12; cc[2] = 1; cc[3] = 0x01; cc[4] = 0x10; cc[5] = 0;
    cc[6] = 0x0a; put_le16(cc + 7, 0x000b); cc[9] = 0x0a;
    put_le16(cc + 10, 0x005d); put_le16(cc + 12, 0x8761);
    CHECK(hb_chip_identity_from_cc(cc, 14, &id), "identity parses");
    CHECK(id.hci_version == 0x0a && id.hci_revision == 0x000b &&
          id.manufacturer == 0x005d && id.lmp_subversion == 0x8761, "identity fields");
    CHECK(hb_rtl_chip_for(&id) != NULL && !strcmp(hb_rtl_chip_for(&id)->name, "RTL8761BU"),
          "RTL8761BU table entry");
    CHECK(hb_rtl_in_rom_mode(&id), "known part can be in ROM mode");
    cc[0] = 0x0f;
    CHECK(!hb_chip_identity_from_cc(cc, 14, &id), "wrong event rejected");

    /* the RTL8761CU row leaves the HCI version open, like btrtl's table */
    id.hci_version = 0x0c;
    id.hci_revision = 0x000e;
    CHECK(hb_rtl_chip_for(&id) != NULL && !strcmp(hb_rtl_chip_for(&id)->name, "RTL8761CU"),
          "RTL8761CU row matches any HCI version");

    id.lmp_subversion = 0x8852;
    id.hci_revision = 0x000c;
    id.hci_version = 0x0c;
    CHECK(hb_rtl_chip_for(&id) && hb_rtl_chip_for(&id)->firmware_file_v2 &&
          !strcmp(hb_rtl_chip_for(&id)->firmware_file_v2, "rtl8852cu_fw_v2.bin"),
          "RTL8852C names the _v2 file first");
    id.lmp_subversion = 0xdfc6;          /* patched identity */
    id.hci_revision = 0xd922;
    CHECK(hb_rtl_chip_for(&id) == NULL && !hb_rtl_in_rom_mode(&id),
          "a patched identity is not a ROM row");

    /* family display names live next to the enum */
    CHECK(!strcmp(btchip_family_name(HB_BT_FAMILY_REALTEK), "Realtek") &&
          !strcmp(btchip_family_name(HB_BT_FAMILY_CSR), "CSR") &&
          !strcmp(btchip_family_name(HB_BT_FAMILY_BARROT), "Barrot") &&
          !strcmp(btchip_family_name(HB_BT_FAMILY_MEDIATEK), "MediaTek") &&
          !strcmp(btchip_family_name(HB_BT_FAMILY_BROADCOM), "Broadcom") &&
          !strcmp(btchip_family_name(HB_BT_FAMILY_INTEL), "Intel") &&
          !strcmp(btchip_family_name(HB_BT_FAMILY_QUALCOMM), "Qualcomm") &&
          !btchip_family_name(HB_BT_FAMILY_OTHER)[0],
          "family names");
}

static void test_v1(void)
{
    unsigned char fw[64];
    unsigned char *out = NULL;
    size_t out_len = 0, len = 52;
    char why[128];
    hb_rtl_target t = { 0x8761, 5, 0 };

    memset(fw, 0, sizeof fw);
    memcpy(fw, "Realtech", 8);
    fw[8] = 0x11; fw[9] = 0x22; fw[10] = 0x33; fw[11] = 0x44;
    put_le16(fw + 12, 2);
    /* table at 14: ids (4 bytes), lengths (4), offsets (8), data at 34 and 40 */
    put_le16(fw + 14, 7);            /* rom 6 -> wanted 7 (first entry, not ours) */
    put_le16(fw + 16, 6);            /* ours: rom 5 -> wanted 6 */
    put_le16(fw + 18, 3);
    put_le16(fw + 20, 5);
    put_le32(fw + 22, 34);           /* first patch */
    put_le32(fw + 26, 40);           /* our patch at 40 */
    fw[34] = 'x'; fw[35] = 'x'; fw[36] = 'x';
    memcpy(fw + 40, "PATCH", 5);
    put_extension(fw + 45, 14);      /* RTL8761A/B/C project */

    CHECK(hb_rtl_build_image(fw, len, NULL, 0, &t, &out, &out_len, why, sizeof why),
          "v1 image builds (%s)", why);
    CHECK(out_len == 5 && out[0] == 'P' && out[1] == 0x11 && out[2] == 0x22 &&
          out[3] == 0x33 && out[4] == 0x44,
          "v1 picks the chip's patch and stamps the file version");
    free(out);
    out = NULL;

    t.rom_version = 9;
    CHECK(!hb_rtl_build_image(fw, len, NULL, 0, &t, &out, &out_len, why, sizeof why) &&
          strstr(why, "ROM version 9"), "v1 missing patch reports the ROM version");
    t.rom_version = 5;

    t.lmp_subversion = 0x8723;
    CHECK(!hb_rtl_build_image(fw, len, NULL, 0, &t, &out, &out_len, why, sizeof why) &&
          strstr(why, "another chip"), "v1 refuses a file for another chip");
    t.lmp_subversion = 0x8761;

    CHECK(!hb_rtl_build_image(fw, len - 4, NULL, 0, &t, &out, &out_len, why, sizeof why) &&
          strstr(why, "extension"), "v1 refuses a file without the extension signature");
}

static size_t v2_sub(unsigned char *p, unsigned eco, unsigned priority, unsigned key,
                     const char *data, size_t n)
{
    p[0] = (unsigned char)eco;
    p[1] = (unsigned char)priority;
    p[2] = (unsigned char)key;   /* cb[0] for snippets, key id for security */
    p[3] = 0;
    put_le32(p + 4, (unsigned)n);
    memcpy(p + 8, data, n);
    return 8 + n;
}

static size_t v2_section(unsigned char *p, unsigned type, unsigned count)
{
    size_t at;

    put_le32(p, type);
    put_le32(p + 4, 0);              /* length fixed by the caller */
    at = 8;
    put_le16(p + at, count);
    p[at + 2] = p[at + 3] = 0;
    return at + 4;
}

static void test_v2(void)
{
    unsigned char fw[512];
    unsigned char *out = NULL;
    size_t out_len = 0, pos, at;
    char why[128];
    hb_rtl_target t = { 0x8761, 5, 0 };

    memset(fw, 0, sizeof fw);
    memcpy(fw, "RTBTCore", 8);
    put_le32(fw + 16, 3);
    pos = 20;

    /* snippets: BB(2), AA(1), XX(other eco), DD(1) */
    at = v2_section(fw + pos, 1, 4);
    at += v2_sub(fw + pos + at, 6, 2, 0, "BB", 2);
    at += v2_sub(fw + pos + at, 6, 1, 0, "AA", 2);
    at += v2_sub(fw + pos + at, 5, 1, 0, "XX", 2);
    at += v2_sub(fw + pos + at, 6, 1, 0, "DD", 2);
    put_le32(fw + pos + 4, (unsigned)(at - 8));
    pos += at;

    /* security: SS for key 7, TT for key 9, same eco */
    at = v2_section(fw + pos, 3, 2);
    at += v2_sub(fw + pos + at, 6, 0, 7, "SS", 2);
    at += v2_sub(fw + pos + at, 6, 0, 9, "TT", 2);
    put_le32(fw + pos + 4, (unsigned)(at - 8));
    pos += at;

    /* dummy, priority 3 */
    at = v2_section(fw + pos, 2, 1);
    at += v2_sub(fw + pos + at, 6, 3, 0, "CC", 2);
    put_le32(fw + pos + 4, (unsigned)(at - 8));
    pos += at;

    pos += put_extension(fw + pos, 14);

    CHECK(hb_rtl_build_image(fw, pos, (const unsigned char *)"CFG", 3, &t, &out,
                             &out_len, why, sizeof why), "v2 image builds (%s)", why);
    CHECK(out_len == 11 && !memcmp(out, "DDAABBCCCFG", 11),
          "v2 orders equal priorities in reverse file order, skips security, appends config");
    free(out);

    /* a key id keeps the matching security subsections and ignores the config */
    out = NULL;
    t.key_id = 7;
    CHECK(hb_rtl_build_image(fw, pos, (const unsigned char *)"CFG", 3, &t, &out,
                             &out_len, why, sizeof why), "v2 key-id image builds (%s)", why);
    CHECK(out_len == 10 && !memcmp(out, "SSDDAABBCC", 10),
          "v2 with a key id keeps its security subsection and skips the config");
    free(out);
}

/* Read Local Version fake, for the manufacturer-based family check. */
struct idfake {
    unsigned char ev[16];
    int has_ev;
    unsigned manufacturer;
    unsigned lmp_subversion;
};

static int idfake_cmd(void *self, unsigned op, const void *args, int nargs)
{
    struct idfake *f = self;
    (void)args; (void)nargs;
    memset(f->ev, 0, sizeof f->ev);
    f->ev[0] = 0x0e; f->ev[1] = 12; f->ev[2] = 1;
    f->ev[3] = (unsigned char)op; f->ev[4] = (unsigned char)(op >> 8); f->ev[5] = 0;
    f->ev[6] = 0x0a; f->ev[7] = 0x0b; f->ev[8] = 0; f->ev[9] = 0x0a;
    f->ev[10] = (unsigned char)f->manufacturer;
    f->ev[11] = (unsigned char)(f->manufacturer >> 8);
    f->ev[12] = (unsigned char)f->lmp_subversion;
    f->ev[13] = (unsigned char)(f->lmp_subversion >> 8);
    f->has_ev = 1;
    return 1;
}

static int idfake_pump(void *self, int wait_ms)
{
    (void)wait_ms;
    return ((struct idfake *)self)->has_ev;
}

static int idfake_next(void *self, unsigned char *dst, int cap)
{
    struct idfake *f = self;
    int n = f->has_ev ? 14 : 0;
    if (n > cap) n = cap;
    if (n) memcpy(dst, f->ev, (size_t)n);
    f->has_ev = 0;
    return n;
}

static int idfake_acl(void *self, unsigned char *dst, int cap)
{
    (void)self; (void)dst; (void)cap;
    return 0;
}

static void test_is_realtek(void)
{
    struct idfake f;
    hci_t h;

    memset(&f, 0, sizeof f);
    h.ctx = &f;
    h.ops = &(const hci_ops){
        .next_acl = idfake_acl,
        .next_event = idfake_next,
        .pump = idfake_pump,
        .cmd = idfake_cmd,
    };

    f.manufacturer = 0x005d;
    f.lmp_subversion = 0x8761;
    CHECK(hb_rtl_is_realtek(h), "Realtek manufacturer is detected");
    /* rebadges can keep another manufacturer id: the Realtek ROM LMP wins */
    memset(&f, 0, sizeof f);
    f.manufacturer = 0x08e7;
    f.lmp_subversion = 0x8761;
    CHECK(hb_rtl_is_realtek(h), "a known Realtek ROM LMP is detected without the Realtek manufacturer");
    memset(&f, 0, sizeof f);
    f.manufacturer = 0x000a;
    f.lmp_subversion = 0x1234;
    CHECK(!hb_rtl_is_realtek(h), "an unrelated identity is not Realtek");
}

struct fake {
    unsigned char ev[8];
    unsigned op_seen[64];
    unsigned char frag[64][256];
    int frag_len[64];
    int frags;
    int has_ev;
    int rom;
};

static int fake_cmd(void *self, unsigned op, const void *args, int nargs)
{
    struct fake *f = self;
    if (op == 0xfc20) {
        if (f->frags < 64) {
            f->op_seen[f->frags] = op;
            f->frag_len[f->frags] = nargs;
            memcpy(f->frag[f->frags], args, (size_t)nargs);
            f->frags++;
        }
    }
    f->ev[0] = 0x0e;
    f->ev[1] = 3;
    f->ev[2] = 1;
    f->ev[3] = (unsigned char)op;
    f->ev[4] = (unsigned char)(op >> 8);
    f->ev[5] = 0;
    f->has_ev = 1;
    return 1;
}

static int fake_pump(void *self, int wait_ms)
{
    struct fake *f = self;
    (void)wait_ms;
    return f->has_ev;
}

static int fake_next(void *self, unsigned char *dst, int cap)
{
    struct fake *f = self;
    int n;
    if (!f->has_ev) return 0;
    n = 6 < cap ? 6 : cap;
    memcpy(dst, f->ev, (size_t)n);
    f->has_ev = 0;
    return n;
}

static int fake_acl(void *self, unsigned char *dst, int cap)
{
    (void)self; (void)dst; (void)cap;
    return 0;
}

static void test_fragments(void)
{
    struct fake f;
    hci_t hci;
    unsigned char image[505];
    char why[128];
    int i;

    memset(&f, 0, sizeof f);
    memset(image, 0x5a, sizeof image);
    hci.ctx = &f;
    hci.ops = &(const hci_ops){
        .next_acl = fake_acl,
        .next_event = fake_next,
        .pump = fake_pump,
        .cmd = fake_cmd,
        .acl_send = NULL,
        .diag = NULL,
        .close = NULL,
    };
    CHECK(hb_rtl_upload(hci, image, sizeof image, why, sizeof why), "upload succeeds (%s)", why);
    CHECK(f.frags == 3, "505 bytes -> 3 fragments (got %d)", f.frags);
    CHECK(f.frag[0][0] == 0 && f.frag_len[0] == 253, "first fragment header 0, 252 data");
    CHECK(f.frag[1][0] == 1 && f.frag_len[1] == 253, "second fragment header 1");
    CHECK(f.frag[2][0] == 0x82 && f.frag_len[2] == 2, "last fragment has bit 7 and the tail");
    CHECK(!memcmp(f.frag[0] + 1, image, 252) && f.frag[1][1] == image[252], "fragment data in order");
    for (i = 0; i < f.frags; i++) CHECK(f.op_seen[i] == 0xfc20, "fragment sent with 0xfc20");
}


static void test_ensure(const char *dir)
{
    char path[512];
    struct stat st;
    int n;

    CHECK(dir && dir[0], "ensure dir argument");
    n = hb_rtl_ensure_firmware_dir(dir);
    CHECK(n >= 0, "ensure creates dir (%d)", n);
    CHECK(n >= 1, "ensure writes at least the fw blob (%d)", n);
    snprintf(path, sizeof path, "%s/rtl8761bu_fw.bin", dir);
    CHECK(stat(path, &st) == 0 && st.st_size == 44484, "rtl8761bu_fw.bin size");
    snprintf(path, sizeof path, "%s/rtl8761bu_config.bin", dir);
    CHECK(stat(path, &st) == 0 && st.st_size == 6, "rtl8761bu_config.bin size");
    n = hb_rtl_ensure_firmware_dir(dir);
    CHECK(n == 0, "second ensure is a no-op when the files match (%d)", n);
    {
        /* Same size, different bytes: rewritten (review 10). */
        FILE *f;
        snprintf(path, sizeof path, "%s/rtl8761bu_config.bin", dir);
        f = fopen(path, "wb");
        if (f) { fwrite("XXXXXX", 1, 6, f); fclose(f); }
        n = hb_rtl_ensure_firmware_dir(dir);
        CHECK(n == 1, "a same-size file with other bytes is rewritten (%d)", n);
    }
}

struct bfake {
    unsigned op[8];
    unsigned char args[8][16];
    int alen[8];
    int ncmd;
    unsigned char ev[16];
    int evlen;
    int has_ev;
};

static int bfake_cmd(void *self, unsigned op, const void *args, int nargs)
{
    struct bfake *f = self;
    if (f->ncmd < 8) {
        f->op[f->ncmd] = op;
        f->alen[f->ncmd] = nargs;
        if (nargs > 0 && nargs <= 16) memcpy(f->args[f->ncmd], args, (size_t)nargs);
        f->ncmd++;
    }
    if (op == 0xfc80) {
        static const unsigned char vsc[] = {
            0x0e, 0x0c, 0x01, 0x80, 0xfc, 0x00, 0x05, 0x00,
            0x52, 0x8b, 0x2f, 0xb7, 0x60, 0x80
        };
        memcpy(f->ev, vsc, sizeof vsc);
        f->evlen = (int)sizeof vsc;
    } else {
        unsigned char cc[6] = { 0x0e, 0x04, 0x01, (unsigned char)op,
                                (unsigned char)(op >> 8), 0x00 };
        memcpy(f->ev, cc, sizeof cc);
        f->evlen = (int)sizeof cc;
    }
    f->has_ev = 1;
    return 1;
}

static int bfake_pump(void *self, int wait_ms)
{
    struct bfake *f = self;
    (void)wait_ms;
    return f->has_ev;
}

static int bfake_next(void *self, unsigned char *dst, int cap)
{
    struct bfake *f = self;
    int n;
    if (!f->has_ev) return 0;
    n = f->evlen < cap ? f->evlen : cap;
    memcpy(dst, f->ev, (size_t)n);
    f->has_ev = 0;
    return n;
}

static int bfake_acl(void *self, unsigned char *dst, int cap)
{
    (void)self; (void)dst; (void)cap;
    return 0;
}

static void test_barrot_bdaddr(void)
{
    struct bfake b;
    hci_t h;
    static const unsigned char addr[6] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66 };

    memset(&b, 0, sizeof b);
    h.ctx = &b;
    h.ops = &(const hci_ops){
        .next_acl = bfake_acl,
        .next_event = bfake_next,
        .pump = bfake_pump,
        .cmd = bfake_cmd,
    };
    CHECK(hb_barrot_write_bdaddr(h, addr), "Barrot VSC BD_ADDR write succeeds");
    CHECK(b.ncmd == 2, "Barrot write sends VSC then HCI Reset (%d)", b.ncmd);
    CHECK(b.op[0] == 0xfc80 && b.alen[0] == 8 && b.args[0][0] == 0x05 && b.args[0][1] == 0x00,
          "Barrot VSC is 0xfc80 cmd 0x0005 with 6 address bytes");
    CHECK(!memcmp(b.args[0] + 2, addr, 6), "Barrot address is sent in wire order");
    CHECK(b.ncmd > 1 && b.op[1] == 0x0c03 && b.alen[1] == 0, "HCI Reset follows the Barrot BD_ADDR write");
}

int main(int argc, char **argv)
{
    test_identity();
    test_is_realtek();
    test_barrot_bdaddr();
    if (argc > 1) test_ensure(argv[1]);
    test_v1();
    test_v2();
    test_fragments();
    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("ok   realtek firmware: identity, v1/v2 containers, fragments\n");
    return 0;
}

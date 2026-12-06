#!/usr/bin/env python3
"""Gzip copy of the page for browsers that send Accept-Encoding: gzip.

The page carries a per-run token in HB_TOKEN_SLOT, patched in when it is
served. So the deflate stream is cut around it: part A (compressed, then a
sync flush so it ends on a byte), the token as a stored block the server
fills in, part B (compressed, final). The gzip CRC-32 covers the token too,
so the server finishes it at run time from the CRC of part A.

Usage: gen_webpage_gz.py [index.html] [out.h] [i18n.json]
The page bytes are built exactly like gen_webpage.py builds HB_WEBPAGE."""
import json, struct, sys, zlib

src = sys.argv[1] if len(sys.argv) > 1 else "src/web/index.html"
dst = sys.argv[2] if len(sys.argv) > 2 else "src/webpage_gz.h"
i18n = sys.argv[3] if len(sys.argv) > 3 else src.rsplit("/", 1)[0] + "/i18n.json"
SLOT = b"HBTOKENxxxxxxxxxxxxxxxxxxxxxxxxx"

html = open(src, encoding="utf-8").read()
data = json.load(open(i18n, encoding="utf-8"))
html = html.replace("/*I18N*/", json.dumps(data, ensure_ascii=False, separators=(",", ":")))
page = "".join(line + "\n" for line in html.splitlines()).encode("utf-8")

at = page.find(SLOT)
if at < 0 or page.find(SLOT, at + 1) >= 0:
    sys.exit("gen_webpage_gz: the page must hold the token slot exactly once")
a, b = page[:at], page[at + len(SLOT):]

ca = zlib.compressobj(9, zlib.DEFLATED, -15)
part_a = ca.compress(a) + ca.flush(zlib.Z_SYNC_FLUSH)
cb = zlib.compressobj(9, zlib.DEFLATED, -15)
part_b = cb.compress(b) + cb.flush(zlib.Z_FINISH)
n = len(SLOT)
stored = bytes([0x00, n & 0xFF, n >> 8, ~n & 0xFF, (~n >> 8) & 0xFF])
head = bytes([0x1F, 0x8B, 8, 0, 0, 0, 0, 0, 2, 0xFF])   # no name, mtime 0, best, OS unknown

# Self check with a sample token, the way the server assembles it.
tok = b"0123456789abcdef0123456789abcdef"
crc = zlib.crc32(tok, zlib.crc32(a)) & 0xFFFFFFFF
crc = zlib.crc32(b, crc) & 0xFFFFFFFF
gz = head + part_a + stored + tok + part_b + struct.pack("<II", crc, len(page) & 0xFFFFFFFF)
import gzip
if gzip.decompress(gz) != a + tok + b:
    sys.exit("gen_webpage_gz: self check failed")


def arr(name, blob):
    rows = []
    for i in range(0, len(blob), 20):
        rows.append("    " + ",".join("0x%02x" % x for x in blob[i:i + 20]) + ",")
    return "static const unsigned char %s[%d] = {\n%s\n};\n" % (name, len(blob), "\n".join(rows))


out = ("/* Generated from src/web/index.html + i18n.json by scripts/gen_webpage_gz.py. */\n"
       "#ifndef HEARBRIDGE_WEBPAGE_GZ_H\n#define HEARBRIDGE_WEBPAGE_GZ_H\n\n"
       "/* gzip header + deflate of the page up to the token slot (sync flushed). */\n"
       + arr("HB_PAGE_GZ_A", head + part_a + stored) +
       "/* deflate of the page after the token slot (final block). */\n"
       + arr("HB_PAGE_GZ_B", part_b) +
       "#define HB_PAGE_GZ_CRC_A   0x%08xu  /* CRC-32 of the page before the slot */\n"
       "#define HB_PAGE_GZ_SLOT_AT %d  /* byte offset of the slot in HB_WEBPAGE */\n"
       "#define HB_PAGE_GZ_LEN     %d  /* bytes of the whole page */\n\n#endif\n"
       % (zlib.crc32(a) & 0xFFFFFFFF, at, len(page)))
open(dst, "w", encoding="utf-8").write(out)
print("gen_webpage_gz: %d -> %d bytes" % (len(page), len(gz)))

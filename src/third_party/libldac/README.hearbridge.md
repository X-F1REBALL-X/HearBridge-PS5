# libldac (vendored)

Upstream: `https://android.googlesource.com/platform/external/libldac`
(AOSP `platform/external/libldac`, main branch, cloned 2026-12-08).

License: Apache-2.0. See `LICENSE` and `NOTICE` in this directory. The
Sony copyright notice must stay with the source.

HearBridge builds only `src/ldaclib.c` and `src/ldacBT.c`; the latter
`#include`s the rest of `src/`. The `abr/` module is not used (HearBridge
has its own LDAC step controller in `src/a2dp/ldac.c`).

## Local change

Two lines expose the encoder's full 13-step quality ladder
(990/660/492/396/330/282/246/216/198/180/162/150/138 kbps). Upstream's
public API stops at 330 kbps (MQ):

* `src/ldacBT_internal.c`, `ldacBT_assert_eqmid()`: accept
  `LDACBT_EQMID_HQ … LDACBT_EQMID_END`, not just HQ/SQ/MQ.
* `src/ldacBT_internal.h`: `LDACBT_LIMIT_ALTER_EQMID_PRIORITY` is
  `LDACBT_EQMID_END`, so `ldacBT_alter_eqmid_priority()` can walk the
  whole table.

Nothing else is modified. The table itself is upstream and is exactly
the ladder in the LDAC dossier (`~/Scripts/LDAC`, `analysis/ldac-bitrate-ladder.csv`).

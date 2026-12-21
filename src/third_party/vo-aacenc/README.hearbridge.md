# vo-aacenc (vendored)

Fixed-point MPEG-2,4 AAC-LC encoder for the A2DP source. Encoder only; the
A2DP capability negotiation and LATM packetisation live in `src/a2dp/aac.c`
and `src/a2dp/aac_enc.c`.

## Upstream

- VisualOn vo-aacenc, as mirrored at <https://github.com/mstorsjo/vo-aacenc>,
  commit `a277487e051e92e99a532294eed3c673f4d879f2`.
- Originally AOSP `frameworks/av` / `external/aac` (VisualOn), Apache-2.0.

## Why this encoder

The PS5 payload import allow-list (`scripts/imports-1.0.2.txt`) has no math
library symbols at all. vo-aacenc is fully fixed-point: it includes no
`<math.h>` and calls no libm function (every `sin`/`cos`/`pow`/`log`/`sqrt`
in the tree is a comment describing how a ROM table was generated, or an
internal fixed-point helper such as `pow2_xy` / `rsqrt` / `iLog4`). It
builds clean with `prospero-clang -std=c11` and adds no new ELF imports.
faac was rejected: it is floating-point and pulls in libm pervasively.

## What is vendored

- `aacenc/src/*.c`, `aacenc/inc/*.h` — the encoder core.
- `aacenc/basic_op/*` — fixed-point primitives (`oper_32b.c` defines
  `rsqrt`/`iLog4`, renamed via `ADD_PREFIX` in `typedefs.h`).
- `common/cmnMemory.c`, `common/include/*.h` — the VO memory operator
  (malloc/free/memset/memcpy — all on the import allow-list) and the public
  API headers (`voAAC.h`, `voAudio.h`, …).
- `LICENSE` (Apache-2.0) and `NOTICE`.

Not vendored: the ARM assembly under `aacenc/src/asm` (the portable C paths
are used instead), the `aac-enc.c` example, `wavreader`, and the autotools
build files. `voAMRWB.h` (an unrelated codec) was dropped.

## Local changes

1. **Per-frame size cap.** An A2DP media packet carries one AAC frame and
   must not exceed the sink's L2CAP MTU (672 bytes on many headsets). With
   the stock 6144-bit-per-channel reservoir, frames on transients reached
   ~764 bytes at ~207 kbps. Added `AACENC_PARAM.maxFrameBytes` (voAAC.h),
   `AACENC_CONFIG.maxFrameBits` (aacenc_core.h, default 0 = off), applied in
   `AacEncOpen` (aacenc_core.c, caps `qcInit.maxBits`) and in `QCInit`
   (qc_main.c, caps the element's `maxBits`, `maxBitResBits` and
   `bitResLevel`, because `InitElementBits` uses the fixed constant). With
   the cap no frame exceeds it; the average bit rate is unchanged.
   Marked `HearBridge:` in the source.

The only portability note: `aacenc/src/tns.c` uses the
BSD `__unused` attribute, which the prospero/FreeBSD sysroot provides. The
host unit test (`make test-aac`) builds with gcc, which does not, so that
target passes `-D__unused=__attribute__((__unused__))`. The PS5 build needs
no such define.

## Build flags

Compile the vendored sources with `-w -fwrapv -fno-strict-aliasing
-ffp-contract=off` (fixed-point code that relies on two's-complement
wrapping), matching the lhdcv5 vendoring.

# lhdcv5 (vendored)

Portable C99 LHDC V5 encoder for the A2DP source. This is the encoder
only; the A2DP negotiation and packetisation live in `src/a2dp/lhdc.c`.

## Upstream

- C port: <https://github.com/WillyBilly06/LHDC-V5-Encoder>, commit
  `3f9d1980fa9c57cdfb78792f9455a7dbac50edda`.
- Original: AOSP `platform/packages/modules/Bluetooth`,
  `system/audio/codecs/lhdcv5`, tag `android-17.0.0_r1`, commit
  `c77db469de80f86660bc053bec4dee0c5d4b947c` (Apache-2.0).

The C port was verified bit-exact against the AOSP Rust encoder for every
sample rate, S16/S24 input, bitrate index and mid-stream bitrate switch.
The AOSP source is the reference: this is the same bitstream.

## Local changes

1. **No libm.** `src/lhdcv5_math.c` now has deterministic double-precision
   `lv5e_sin`, `lv5e_cos` and `lv5e_floor`; `lhdcv5_fft.c` and
   `lhdcv5_freq.c` use them. They run only while building fixed-point
   tables at init. The generated tables are identical to the libm ones
   (verified bit-exact over the full conformance matrix), and the console
   ELF adds no `cos`/`sin`/`floor` imports (the PS5 import allowlist has
   none, and `scripts/check_imports.sh` rejects new ones).
2. Nothing else differs from the C port.

## Build flags

The codec relies on two's-complement wrapping. Compile it with **all** of:

```sh
-fwrapv -fno-strict-aliasing -ffp-contract=off
```

Without `-fwrapv`, signed-overflow UB lets clang change the arithmetic at
some inputs: the stream still decodes, but it is no longer bit-exact.
`-ffp-contract=off` keeps float expressions from being fused into FMA on
targets that have it. The host test (`make test-lhdc`) and `ps5.mk` use
these flags.

For HearBridge only 48 kHz is needed, so `ps5.mk` also sets
`-DLHDCV5_MAX_SAMPLE_RATE=48000` (about 51 KB of context instead of
117 KB). The capped build remains bit-exact at 44.1/48 kHz.

## Licence

Apache-2.0. See `LICENSE` and `NOTICE` (which also carries the KISS FFT
BSD-3-Clause notice for `src/lhdcv5_fft.c`).

## Note on the name

LHDC is a codec name of Savitech/HWA. This code is Google's Apache-2.0
implementation, used for interoperability; it is not certified or endorsed
by Savitech.

# libfreeaptx (vendored)

Upstream: `https://github.com/regularhunter/libfreeaptx`
(maintenance fork of `pali/libopenaptx`, commit
`476e2d56b0374c643c50bc37ab5cfee3012e2144`).

License: LGPL-2.1-or-later. See `COPYING` and the copyright headers in
`freeaptx.c` / `freeaptx.h`. LGPL-2.1 is compatible with this project's
GPL-3.0-or-later.

HearBridge builds `freeaptx.c` and uses `aptx_init(hd)` for classic aptX
(`hd = 0`) and aptX HD (`hd = 1`). aptX LL has no separate encoder in this
library; the AltA2DP analysis shows the driver reuses the classic 4-byte
block path for LL, so HearBridge does the same.

No local changes. The encoder takes 24-bit stereo and makes 4-byte (aptX/LL)
or 6-byte (aptX HD) blocks from four samples per channel.

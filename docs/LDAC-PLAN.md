# Adding LDAC to HearBridge PS5 — feasibility and integration plan

Status: **implemented in this tree.** The wire layer, vendored encoder,
AVDTP negotiation, stream path, ABR and page button are in place and the
payload builds; on-console verification with a real LDAC sink (Nothing
Ear) is the remaining step. This document maps the LDAC dossier
(`~/Scripts/LDAC`, the Windows "Alternative A2DP Driver" analysis) onto
this codebase, names the exact places that change, and records the host
experiments that back the design.

The short version:

* LDAC is a normal classic A2DP codec. HearBridge already has everything
  below the codec: L2CAP, AVDTP, RTP, pacing, retries, delay reports and a
  codec-switch path.
* HearBridge captures **48 kHz stereo s16**, and LDAC supports exactly
  **48 kHz stereo** — no resampler is needed. That is the single biggest
  reason this port is small.
* The encoder is **AOSP `external/libldac` (Apache-2.0)**. It builds with
  plain C11, is ~7 kLOC, and encodes 990 kbps at ~300× realtime here. Its
  internal quality ladder is *byte-for-byte* the ladder in the dossier
  (990/660/492/396/330/282/246/216/198/180/162/150/138 kbps), which is
  strong evidence that the Windows driver wraps the same encoder.
* The A2DP media framing the dossier describes (`12-byte RTP + 1-byte
  frame count + LDAC frames`) is already what `avdtp_build_media()`
  writes; LDAC needs no new framing code, only a new payload producer.
* The real work is: parse/advertise the Sony capability element, build
  the LDAC `SET_CONFIGURATION`, and add an encoder/packer branch. The
  wire helpers for the first two are in `src/a2dp/ldac.c`, with
  `tests/test_ldac.c` (both new, see §7).

---

## 1. The wire contract (from the dossier, cross-checked)

### 1.1 Media Codec capability element — 12 bytes

```
07 0A 00 FF 2D 01 00 00 AA 00 <freq mask> <channel mask>
│  │  │  │  └─────┬────┘ └──┬──┘ └─────┬─────┘
│  │  │  │        │         │          └─ one-hot selection / mask
│  │  │  │        │         └─ codec id 0x00AA (LDAC)
│  │  │  │        └─ vendor id 0x0000012D (Sony, little-endian)
│  │  │  └─ codec type 0xFF = non-A2DP / vendor
│  │  └─ media type 0x00 = audio
│  └─ LOSC = 10
└─ service category 7 = MEDIA_CODEC
```

Sources agree on this layout:

* dossier `docs/05-avdtp-and-codecs.md` §2.1 (builder at `0x140084018`,
  parser insisting on length 12);
* BlueZ `profiles/audio/avdtp.{c,h}`: `avdtp_media_codec_capability` has
  a media-type octet followed by a full codec-type octet, and
  `a2dp_ldac_t` is `vendor_id(4) + codec_id(2) + frequency + channel_mode`;
* libldac's public constants: `LDACBT_CHANNEL_MODE_STEREO 0x01`,
  `DUAL_CHANNEL 0x02`, `MONO 0x04`, and `LDACBT_MTU_REQUIRED 679`.

### 1.2 Configuration bytes

| Byte | Meaning | Values |
|---|---|---|
| 10 | sampling frequency | `0x20` 44.1k · `0x10` 48k · `0x08` 88.2k · `0x04` 96k · `0x02` 176.4k · `0x01` 192k |
| 11 | channel mode | `0x01` stereo · `0x02` dual channel · `0x04` mono |

The value sent in `SET_CONFIGURATION` is **one-hot** (one frequency bit,
one channel bit); the value the sink advertises is a **mask**. Bit depth
(16/24) is local and never goes on the wire.

HearBridge will offer **`0x10 0x01` (48 kHz stereo)** and nothing else:

* capture is 48 kHz stereo, and there is no resampler or downmix in the
  payload (`src/main.c`, `stream_setup` rejects any other format);
* dual channel means two independent stereo streams; mono needs a
  downmix. Neither exists. A 44.1 kHz-only sink cannot be served — LDAC
  is then unavailable on that device, exactly like an SBC sink that
  cannot take 48 kHz today.

### 1.3 Media packet

```
┌──────── 12 bytes ────────┐ ┌ 1 B ┐ ┌──────────── n bytes ────────────┐
│ RTP (V=2, PT=96, seq, ts, SSRC) │ frame │  LDAC frames, each with its │
└──────────────────────────┘ │ count │  3-byte LDAC frame header + data│
                             └───────┘  (produced by libldac)            ┘
```

* `pkt[12] = frame_num & 0x0F` — the dossier's driver additionally keeps
  bit 4 of that byte; PipeWire and PulseAudio write only the frame count
  (upper bits zero), and that is what HearBridge's existing builder does.
  Start with frame count only; if a specific sink rejects it, mirror the
  driver and OR `0x10`.
* Timestamp advances by `128 × frame_num` samples.
* The encoder packet contains complete LDAC frames; at 48 kHz one frame
  is 128 samples (2.667 ms).

---

## 2. What HearBridge already has

| Piece | Where | State for LDAC |
|---|---|---|
| L2CAP + ACL, pacing, retransmit, credits | `src/a2dp/btlink.c` | reusable, codec-agnostic |
| AVDTP discover / get caps / set config / open / start / close / switch | `src/a2dp/avdtp.c` | SBC-specific capability handling; envelope reusable |
| RTP + media header + payload | `src/a2dp/avdtp_media.c:100` | **already exactly LDAC framing** (`13 + len`) |
| 48 kHz stereo s16 capture | `avcap2` + `src/main.c` | matches LDAC 48k stereo |
| EQ / night / gain / limiter | `src/main.c` stream loop | runs before the codec, unchanged |
| Bitpool/queue adaptive controller | `src/a2dp/rate.c` | same inputs a LDAC ABR controller needs |
| Codec switch without dropping the ACL | `src/a2dp/cswitch.c`, `avdtp_switch_codec()` | reusable; needs an LDAC pick |
| Per-headset prefs and page | `src/hsprefs.*`, `src/ctl.*`, `src/web/index.html` | needs a fourth/ﬁfth codec id |

So this is not "port an A2DP stack". It is "add one codec endpoint".

---

## 3. Encoder: vendor AOSP libldac

Repository: `https://android.googlesource.com/platform/external/libldac`
(`src/ldaclib.c`, `src/ldacBT.c` and the files they `#include`; 7.2 kLOC).
License: **Apache-2.0** (`LICENSE`, `NOTICE`, `MODULE_LICENSE_APACHE2`),
compatible with HearBridge's GPL-3.0-or-later; vendor it under
`src/third_party/libldac/` (or `src/a2dp/libldac/`) with both license
files, and add the Sony attribution to `README.md` Credits.

API mapping (public `inc/ldacBT.h`):

| Need | libldac call |
|---|---|
| create/free | `ldacBT_get_handle()` / `ldacBT_free_handle()` |
| configure | `ldacBT_init_handle_encode(h, mtu, eqmid, channel_mode, fmt, sample_rate)` |
| encode 128 samples/ch | `ldacBT_encode(h, pcm, &pcm_used, out, &out_sz, &frame_num)` |
| preset | `ldacBT_set_eqmid(h, HQ/SQ/MQ)` |
| one step up/down | `ldacBT_alter_eqmid_priority(h, ±1)` |
| live bitrate | `ldacBT_get_bitrate(h)` |

This is the same surface the dossier found in the Windows driver
(`init`, `set_bitrate`, `encode`), which is why the mapping is 1:1.

### 3.1 Host experiment (verified)

Built the two translation units with clang and encoded a 1 kHz sine:

```
$ clang -std=c11 -O2 -Iinc -c src/ldaclib.c -o ldaclib.o
$ clang -std=c11 -O2 -Iinc -c src/ldacBT.c  -o ldacBT.o
$ ./smoke 0 1008
eqmid=0 mtu=1008: 5000 calls, 5000 LDAC frames, 1650000 bytes,
990.0 kbps, 13333.3 ms audio, 37.6 ms wall (354.5x realtime)
$ ./smoke 1 1008
eqmid=1 ... 659.7 kbps ... (376.7x realtime)
$ ./smoke 2 1008
eqmid=2 ... 329.9 kbps ... (399.7x realtime)
```

On the PS5 (8-core Zen 2) this is far below one core. The library is
small: the two objects total ~42 KB at `-O2`, and one encoded handle is
~12 KB of heap.

### 3.2 MTU and packet packing

libldac reserves an 18-byte transport header and requires
`mtu >= LDACBT_MTU_REQUIRED == 679`. HearBridge's A2DP header is 13
bytes, so pass:

```c
ldacBT_init_handle_encode(h, peer_media_mtu + 5, ...);
```

Then libldac's `mtu - 18` payload budget equals `peer_media_mtu - 13`,
which is exactly what the A2DP `MTU` allows. Verified at `mtu = 684`
(= 679 + 5):

```
eqmid 0 @ mtu 684: 600 packets in 1200 calls, frames/packet 2.00, bytes 660..660, bitrate 990
eqmid 1 @ mtu 684: 400 packets in 1200 calls, frames/packet 3.00, bytes 660..660, bitrate 660
eqmid 2 @ mtu 684: 200 packets in 1200 calls, frames/packet 6.00, bytes 660..660, bitrate 330
```

Every packet is 660 bytes of frames + our 13-byte header = 673 bytes.
`btlink` fragments only if the controller's ACL payload is smaller
(`btlink_acl_payload_max()` defaults to 1021); a normal EDR controller
sends it in one 2-DH5 (679-byte payload) or 3-DH5 packet.

**Requirement:** the sink's media L2CAP MTU must be **≥ 679**. Real LDAC
sinks advertise at least that (they have to), but the code must check
`btlink_chan_peer_mtu()` after the media channel is open and fall back to
SBC if it is 672. Note the current code offers MTU 672 in its own
`CFG_REQ`; that is the *receive* direction and irrelevant here — the
sink's own `CFG_REQ` supplies `peer_mtu` (see `btlink.c:1009,1797`).

### 3.3 The 13-step ladder

libldac's private table (`src/ldacBT_internal.c`) is exactly the dossier's
ladder, with the same 2/3/4/…/14 frames-per-packet row:

```
990, 660, 492, 396, 330, 282, 246, 216, 198, 180, 162, 150, 138 kbps
```

Public `ldacBT_alter_eqmid_priority()` can only reach HQ→SQ→492→396→330;
the assert and the priority limit stop at MQ (330). The Windows driver
clearly reaches 138, so the port needs one of:

1. **Two-line patch in the vendored copy** (recommended):
   * `ldacBT_assert_eqmid()` accepts `LDACBT_EQMID_HQ … LDACBT_EQMID_END`;
   * `LDACBT_LIMIT_ALTER_EQMID_PRIORITY` becomes `LDACBT_EQMID_END`.
   Verified: all 13 steps then initialize and report 990…138 kbps. This is
   Apache-2.0-permitted and is a build-time change, not a runtime hack.
2. Drive the lower-level `ldaclib_set_encode_frame_length()` directly.
   More code and more coupling; keep as a fallback if patching is
   unacceptable.

If neither is done, the port still works with the public 5 steps and
MQ-floor ABR; it just loses the SQ/MQ deep floors (216/138 kbps).

---

## 4. Where the code changes

### 4.1 Codec id and prefs

* `src/hsprefs.h:9` — add `HB_CODEC_LDAC` before `HB_CODEC_N` (index 4).
  Keep `HB_CODEC_AUTO` = 0 so existing prefs files and the page keep
  their meaning.
* `src/hsprefs.c` — add `"ldac"` to `g_codec_keys` (order must match the
  enum). `held`/`held_bp` remain SBC-only; LDAC does not use them.
* `src/ctl.h:26` — comment only (`codec_pref` is already generic).
* `src/a2dp/cswitch.c` — no structural change; it passes `want` through.

Auto stays **plain SBC**. LDAC is offered only when the user picks it,
matching today's HQ/XQ policy and avoiding surprise 990 kbps streams on
crowded links.

### 4.2 AVDTP capability discovery

Today `parse_sbc_caps()` (`avdtp.c:328`) only recognizes codec type 0
(SBC). Add, in the same walk, a call to the new helper:

```c
hb_ldac_caps lc;
if (hb_ldac_parse_caps(caps, len, &lc)) {
    s->sink.have_ldac = 1;
    s->sink.ldac = lc;            /* freq/chan masks */
}
```

`avdtp_sink_info` (`avdtp.h:29`) gains `have_ldac` and the masks.

### 4.3 Codec selection

Generalize `pick_sbc_config()` (`avdtp.c:387`) into `pick_codec_config()`:

```c
if (want == HB_CODEC_LDAC || (want == HB_CODEC_AUTO && ...)) {
    if (!hb_ldac_pick(&s->sink.ldac, s->ldac_cfg, &why)) {
        log_line("ldac: NOT SUPPORTED: %s", why);
        /* fall through to SBC unless the user explicitly asked LDAC */
    } else {
        s->codec.codec = HB_CODEC_LDAC;
        s->codec.name  = "LDAC";
        s->codec.ceil  = 0;       /* not a bitpool */
        s->sink.sample_rate = 48000;
        s->sink.channels = 2;
        s->codec.avail |= 1 << HB_CODEC_LDAC;
        return 1;
    }
}
```

`avdtp_codec_pick` (`avdtp.h:22`) needs either a `kind` field or a
union: SBC uses `cfg[4]`; LDAC uses `cfg[2]`. A `codec` field already
exists, so branch on it. Log the sink's frequency/channel masks and the
chosen `0x10 0x01`.

### 4.4 SET_CONFIGURATION

`configure_and_start()` (`avdtp.c:596`) currently hardcodes:

```c
body[n++] = 0x07; body[n++] = 0x06;   /* Media Codec, length 6 */
body[n++] = 0x00; body[n++] = 0x00;   /* audio, SBC */
memcpy(body + n, s->sbc_cfg, 4); n += 4;
```

Branch:

```c
if (s->codec.codec == HB_CODEC_LDAC) {
    n += hb_ldac_build_ie(body + n, s->ldac_cfg);   /* 12 bytes */
} else {
    body[n++] = 0x07; body[n++] = 0x06;
    body[n++] = 0x00; body[n++] = 0x00;
    memcpy(body + n, s->sbc_cfg, 4); n += 4;
}
```

Delay Reporting (`0x08 0x00`) can be appended for both codecs; the
existing retry-without-delay path stays. On rejection, fall back to SBC
as today (`s->codec.codec != HB_CODEC_SBC` branch becomes "not SBC").

Other AVDTP paths:

* `avdtp_answer_remote()` SET_CONFIGURATION (`avdtp.c:117`) — if the sink
  drives, accept an LDAC element when it selects 48 kHz stereo; reject
  others with "unsupported configuration". This is the Xbox-style path;
  optional for v1 but cheap.
* `avdtp_answer_remote()` GET_CAPABILITIES (`avdtp.c:71`) and
  GET_CONFIGURATION — advertise/echo the LDAC element when LDAC is
  enabled, instead of SBC only.
* `avdtp_switch_codec()` (`avdtp.c:806`) — works once
  `pick_codec_config()` understands LDAC; reset the encoder and RTP
  counters as it already does.
* `avdtp_setup()`'s "last resort SBC on any SEP" path must not select
  LDAC; keep SBC as the fallback.

### 4.5 Media MTU guard

After the media channel opens and `peer_mtu` is known:

```c
if (s->codec.codec == HB_CODEC_LDAC && btlink_chan_peer_mtu(link, s->media_scid) < 679) {
    log_line("ldac: sink media MTU %u < 679, falling back to SBC", mtu);
    /* CLOSE, pick SBC, SET_CONFIGURATION, OPEN, media, START */
}
```

Implementing it as a loop around the existing `configure_and_start`
steps is simpler than a special case. If the fallback happens before
`START`, no audio is lost.

### 4.6 Encoder adapter

New `src/a2dp/ldac_enc.{c,h}`, compiled only when libldac is present
(`-DHB_HAVE_LDAC`, sources in `ps5.mk`):

```c
typedef struct hb_ldac_enc hb_ldac_enc;

hb_ldac_enc *hb_ldac_open(int peer_mtu, int eqmid, int sample_rate);
void         hb_ldac_close(hb_ldac_enc *e);
/* Feed interleaved s16, any number of frames; returns a complete
 * codec packet in out[] (0 when libldac is still buffering). */
int  hb_ldac_encode(hb_ldac_enc *e, const int16_t *pcm, int frames,
                    uint8_t *out, size_t out_max, int *frame_num);
int  hb_ldac_set_step(hb_ldac_enc *e, int step);     /* 2..14 */
int  hb_ldac_step(const hb_ldac_enc *e);
int  hb_ldac_kbps_now(const hb_ldac_enc *e);
```

Implementation notes:

* feed fixed **128 samples/channel** calls; libldac buffers and emits a
  packet every 2–6 calls (see §3.2);
* `hb_ldac_open()` passes `peer_mtu + 5` and `LDACBT_SMPL_FMT_S16`; the
  handle is created once per stream;
* `hb_ldac_encode()` returns `frame_num` so the caller can set
  `pkt[12]` and advance the timestamp by `128 * frame_num`;
* the adapter owns the two-line ladder patch, so callers only see steps.

### 4.7 Stream path (`src/main.c`)

The packer (`src/main.c:2262–2460`, `packer_feed()` at 2404) is the
only SBC-aware media code. Two options:

**A. Branch (smallest patch).** Keep `sbc_encoder` for SBC; add
`hb_ldac_enc *lenc` and branch in `packer_feed()`/`packer_flush()`:

```c
if (av->codec.codec == HB_CODEC_LDAC) {
    int fn = 0, n = hb_ldac_encode(lenc, pcm, frames, pk.buf, sizeof pk.buf, &fn);
    if (n > 0) avdtp_send_media(av, pk.buf, n, 128 * fn, fn);
    return 1;
}
```

Sizing/rate adaptation also branches: LDAC has no `fsz`/bitpool; the
encoder decides packet size. `packer_fit()`, `packer_size()` and
`tune_link()` must skip the SBC frame/bitpool math for LDAC.

**B. Encoder vtable (cleaner long term).** `struct hb_codec_enc { open,
feed, flush, set_step, kbps, ... }` with SBC and LDAC implementations.
Given only two codecs, A is fine now; B is the refactor if aptX/AAC are
ever added.

Stream setup (`main.c:2610`):

* do not reject LDAC in the `scfg.sample_rate != 48000` guard — LDAC is
  always 48 kHz/stereo, so the guard passes;
* open `hb_ldac_open(mtu, preset, 48000)` instead of `sbc_encoder_open`;
* `pk.samples_per = 128`;
* the RTP/SSRC/seq setup is unchanged;
* the debug dump (`avdtp_dump_open`) can keep writing the same
  `HBMD1` format; only the decoder side differs.

### 4.8 ABR / quality control

The dossier's controller maps cleanly onto `src/a2dp/rate.c`:

| Dossier | HearBridge input |
|---|---|
| queue depth / delay events | `btlink_tx_backlog()`, `btlink_tx_dropped()` |
| `AbrLongTermPeriod` 1000 ms | existing `tune_link()` 1 s tick |
| quality step 2..14 | `hb_ldac_set_step()` |
| target / floor per preset | `hb_ldac_eqmid_step()` / `hb_ldac_abr_floor_step()` |
| movement ±2 steps | `AbrBufferHighShortTermAction` |

Add `hb_ldac_rate_update()` next to `hb_rate_update()` with the same
down/up timers (`HB_RATE_SLACK`, 300 ms down, 4 s calm, 30 s re-probe).
Start simple:

```
target = preset step (HQ 2, SQ 3, MQ 6)
floor  = {HQ 6, SQ 9, MQ 14}
on congestion: step = min(step + 2, 14), at most 1 change / 300 ms
on calm:       step = max(step - 2, target), every 4 s
clamp to [2, 14]
```

Then tune the constants on hardware. Optionally call libldac's
`ldac_ABR_*` module instead, but its public moves stop at 330 kbps and it
does not expose the dossier's full floors; the local controller is the
better match.

Setting a new step mid-stream calls `ldacBT_set_eqmid()` / the patched
all-13 path and takes effect on the next LDAC frame; the RTP timestamp
does not change.

### 4.9 Page and settings

* `src/web/index.html:1448` — add a fifth segmented button
  `<button id="cd4">LDAC</button>`; the grid CSS uses
  `repeat(4, …)` in two places (`:907`, `:1240`) and must become 5 (or
  `auto-fit`).
* `:1699` — `var CN=['','SBC','SBC HQ','SBC-XQ','LDAC']`.
* `:1705`, `:1878` — loops `ci < 4` → `ci < 5`.
* `src/web/i18n.json` — update `codecHint`/`codecWait`; untranslated
  languages fall back to English (the page already handles that).
* `make webpage` regenerates `src/webpage.h`, `src/webpage_gz.h`; the
  existing `test-control` staleness check enforces it.
* The live status chip already prints `S.codec`, so `"LDAC"` shows up
  with no JS change.

### 4.10 Build

`ps5.mk:21` add:

```
src/a2dp/ldac.c src/a2dp/ldac_enc.c \
src/third_party/libldac/src/ldaclib.c src/third_party/libldac/src/ldacBT.c
```

and `-Isrc/third_party/libldac/inc` to `CFLAGS`. `ldac.c` is already
host-tested; it can be added now. `ldac_enc.c` and the vendor sources
should arrive together.

---

## 5. Phases and effort

| Phase | Work | State |
|---|---|---|
| 0 | Wire helpers + host test (`ldac.c`, `test_ldac.c`) | **done** |
| 1 | Vendor libldac, build both objects for host + PS5 | **done** |
| 2 | Encoder adapter `ldac_enc.c`; host test for 990/660/330 and 660-byte packets | **done** |
| 3 | AVDTP parse/pick/SET_CONFIG + MTU guard; fallback to SBC | **done** |
| 4 | Packer branch in `main.c`; console end-to-end | **done**, needs hardware run |
| 5 | ABR controller + presets (`HQ/SQ/MQ`) and page/prefs | **done** |
| 6 | UI button, regenerated page headers, README credit | **done** |

Remaining: connect a real LDAC sink and read the log (see §7a).

---

## 6. Verification plan

Host (no headset):

* `make test-ldac` — element bytes, parse, pick rules, ladder, media
  packet (new, passing).
* `make test` — existing SBC/AVDTP/media tests must stay green.
* Encoder test (phase 2): init at 679/684/1008, check 660-byte payloads,
  frames 2/3/6 and bitrates 990/660/330, and that 48 kHz stereo is
  accepted while 44.1-only/dual-only picks are rejected.
* If an LDAC decoder is available (a real sink or Sony's decoder), a
  loopback SNR check like `tests/sbc_snr.py`; ffmpeg has no LDAC codec,
  so this is hardware-only.

On the console:

1. Connect an LDAC headset, pick **LDAC** on the page.
2. Log must show the sink's masks (`freq=… chan=…`), `SET_CONFIGURATION`
   body `07 0A 00 FF 2D 01 00 00 AA 00 10 01`, media MTU ≥ 679, and
   `LDAC 48000 Hz`.
3. The page should show `LDAC`, 48 kHz, and the live bitrate near
   990/660/330 (if the page is extended to show it).
4. Pull the antenna / walk away: the ABR step should fall and recover;
   no drops at SQ/MQ under normal conditions.
5. Switch to SBC and back on the same ACL (codec switch path); the
   headset must stay connected.

Telemetry to add: `ldac_step`, `ldac_kbps`, `ldac_frames_per_packet`,
`ldac_mtu` in the status JSON, plus the existing drops/backlog.

---

## 7. What is in the tree now

* `src/a2dp/ldac.{c,h}` — capability parse/build, 48 kHz stereo pick,
  13-step ladder, preset/floor mapping and the ABR controller.
* `src/a2dp/ldac_enc.{c,h}` — libldac adapter (128-sample blocks,
  complete packets, step changes).
* `src/third_party/libldac/` — AOSP libldac, Apache-2.0, with the
  two-line all-13-steps change documented in its README.
* `src/a2dp/avdtp.c` — parses the Sony element, offers 48 kHz stereo in
  `SET_CONFIGURATION`, checks the media MTU and falls back to SBC, and
  reports LDAC through the existing codec switch.
* `src/main.c` — LDAC encoder/packer branch, per-packet ABR, `kbps` in
  the status block, and a 120 ms effective buffer floor for LDAC (the
  slider value is kept; the log says when the floor applies).
* `src/hsprefs.*` — `HB_CODEC_LDAC`, `ldac_q=0|1|2` (HQ/SQ/MQ, default
  HQ), `ldac` codec key.
* `src/web/index.html`, `i18n.json`, `webpage*.h` — LDAC button, an
  HQ / SQ / MQ quality row (shown when the sink supports LDAC) and a
  live kbps display.
* `tests/test_ldac.c`, `tests/test_ldac_enc.c` — wire and encoder tests
  (`make test-ldac`, `make test-ldac-enc`, both in `make test`).

`make ps5` builds and the import check is unchanged:

```
check_imports: 71 imports, NEEDED ... within 1.0.2: ok
```

## 7a. Trying it on the console (Nothing Ear)

1. Build and send:

   ```sh
   export PS5_PAYLOAD_SDK=/path/to/ps5-payload-sdk
   export PATH=/opt/homebrew/opt/llvm@18/bin:$PATH   # macOS host builds
   make ps5 && make send PS5_HOST=<console-ip>
   ```

2. Pair the Nothing Ear as usual, open the page, **Connection → Codec →
   LDAC**. LDAC is only enabled once the headset advertised it (the
   button is greyed out otherwise).
3. The log (`/data/hearbridge/hearbridge.log` via `/api/diag`) should show:

   ```
   avdtp: LDAC frequencies ... channels ...
   codec: LDAC 48 kHz stereo selected
   avdtp: SET_CONFIGURATION body (18): 04 04 01 00 07 0A 00 FF 2D 01 00 00 AA 00 10 01
   avdtp: LDAC media MTU 679
   stream: LDAC encoder open, preset HQ, starting at 330 kbps, media MTU 679
   media: LDAC step 6 -> 4 (492 kbps, ...)   # ABR climbing to 990
   ```

   The page status should read `LDAC · 48000 Hz · <n> kbps`.
4. If the headset refuses the configuration, the code falls back to SBC
   and the log says `LDAC ... refused — falling back to SBC` (or the MTU
   message). Nothing Ear should accept it.
5. The **HQ / SQ / MQ** row under the codec buttons sets the preset
   (default HQ) and applies live, without dropping the link. Adaptive
   bitrate stays on: it starts at the preset's floor (330 / 216 / 138
   kbps) and climbs to the preset. The same value is saved as
   `ldac_q=0|1|2` in `/data/hearbridge/prefs/<AABBCCDDEEFF>.txt`.

## 8. Risks and open questions

| Risk | Mitigation |
|---|---|
| Sink advertises LDAC but media MTU < 679 | check `btlink_chan_peer_mtu()`, fall back to SBC (`docs/05` notes several buggy sinks) |
| Sink takes 44.1 kHz only | no resampler: don't offer LDAC, log why (same policy as 48 kHz-only SBC) |
| 990 kbps on a crowded link | default preset **SQ (660)** or **MQ (330)** for v1; HQ only when picked; ABR on by default |
| A2DP payload-header bit 4 | start with frame count only (PipeWire/PulseAudio do); if a sink misbehaves, mirror the driver's `| 0x10` |
| Public libldac stops at 330 kbps | vendor + two-line patch, or use the 5-step public ladder |
| Licensing/attribution | Apache-2.0 is GPL-compatible; ship `LICENSE`/`NOTICE`, credit Sony in README |
| 2-DH5 vs 3-DH5 | 660-byte packets fit 2-DH5 (679-byte payload); verify on the console's controller (`btlink_acl_payload_max`) |
| Codec switch from/to LDAC | reuse `avdtp_switch_codec()`; reset encoder state and RTP; test on a headset that survives reconfigure |

Open (needs hardware):

* Do real sinks accept the first `SET_CONFIGURATION` without
  `GetAllCapabilities`? The existing SBC path already handles both.
* Does any tested sink require the `0x10` bit or SCMS-T? Test with and
  without.
* Actual PS5 controller ACL payload and airtime at 990 kbps, and whether
  the console chip (shared with the DualSense) can sustain HQ.

---

## 9. Reproduction appendix

The encoder experiments in §3 used a throwaway checkout:

```sh
git clone --depth 1 https://android.googlesource.com/platform/external/libldac
cd libldac
clang -std=c11 -O2 -Iinc -c src/ldaclib.c -o ldaclib.o
clang -std=c11 -O2 -Iinc -c src/ldacBT.c  -o ldacBT.o
# link a small main that calls ldacBT_init_handle_encode(..., 1008, ...)
# and ldacBT_encode() on 128-sample blocks
```

Result (Apple arm64, clang 21, `-O2`):

```
eqmid=0 (HQ): 990.0 kbps, 354x realtime
eqmid=1 (SQ): 659.7 kbps, 377x realtime
eqmid=2 (MQ): 329.9 kbps, 400x realtime
```

At `mtu = 684` (the value to pass for a 679-byte A2DP MTU):
2 / 3 / 6 LDAC frames per 660-byte packet for HQ / SQ / MQ.

The two-line ladder patch and its verification (all 13 steps,
990…138 kbps) are described in §3.3.

#!/usr/bin/env python3
"""AAC decode check: decoded s16le stereo vs reference PCM. Finds the codec
delay by cross-correlation on the left channel (a chirp, so the peak is
unique), then requires a sane gain and SNR per channel
and (nearly) the full length. Exit 1 on failure."""
import sys, numpy as np
name, ref_f, dec_f = sys.argv[1], sys.argv[2], sys.argv[3]
min_snr = float(sys.argv[4]) if len(sys.argv) > 4 else 20.0
ref = np.fromfile(ref_f, '<i2').astype(float).reshape(-1, 2)
dec = np.fromfile(dec_f, '<i2').astype(float).reshape(-1, 2)
ok = len(dec) >= len(ref) - 3 * 1024
a, b = ref[:96000, 0], dec[:96000 + 8192, 0]   # left = chirp: one clear peak
n = 1 << int(np.ceil(np.log2(len(a) + len(b))))
c = np.fft.irfft(np.fft.rfft(b, n) * np.conj(np.fft.rfft(a, n)), n)
d = int(np.argmax(c[:8192]))
m = min(len(ref), len(dec) - d) - 4096
r, x = ref[4096:m], dec[4096 + d:m + d]
res = []
for ch in range(2):
    snr = 10 * np.log10(np.sum(r[:, ch] ** 2) / max(np.sum((r[:, ch] - x[:, ch]) ** 2), 1e-9))
    gain = np.dot(r[:, ch], x[:, ch]) / np.dot(r[:, ch], r[:, ch])
    good = snr >= min_snr and abs(gain - 1) < 0.1
    ok = ok and good
    res.append(f"ch{ch} SNR={snr:.1f} dB gain={gain:.3f}")
print(("ok   " if ok else "FAIL ") + f"{name}: decoded by ffmpeg, delay={d}, " + ", ".join(res)
      + f", {len(dec)}/{len(ref)} samples")
sys.exit(0 if ok else 1)

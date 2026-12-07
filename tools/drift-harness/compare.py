#!/usr/bin/env python3
"""Compare the encoder's reconstruction (recon_*.nv12, BC250_DUMP_RECON_FRAMES)
with ffmpeg's software decode of the same stream, frame by frame, bit for bit.
A correct encoder is bit-exact: any difference is drift that the next P-frame
builds on. Also prints decoded-vs-source PSNR, overall and for the last
(partial, padded) macroblock row.

  compare.py <workdir> <width> <coded_height> <visible_height>
workdir holds dec.nv12 (visible size), src.nv12 and dump/recon_*.nv12 (coded size)."""
import glob, os, sys
import numpy as np

D, w, H, vis = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4])
fsv = w * vis * 3 // 2

def frames(path):
    a = np.fromfile(path, np.uint8)
    n = len(a) // fsv
    return a[:n * fsv].reshape(n, fsv)

def psnr(a, b):
    m = np.mean((a.astype(np.int32) - b.astype(np.int32)) ** 2)
    return 99.0 if m == 0 else 10 * np.log10(65025 / m)

dec, src = frames(os.path.join(D, "dec.nv12")), frames(os.path.join(D, "src.nv12"))
rec = sorted(glob.glob(os.path.join(D, "dump", "recon_*.nv12")))
n = min(len(dec), len(rec))
bad = []
for i in range(n):
    r = np.fromfile(rec[i], np.uint8)
    rY = r[:w * H].reshape(H, w)[:vis]
    rC = r[w * H:].reshape(H // 2, w)[:vis // 2]
    dY = dec[i][:w * vis].reshape(vis, w)
    dC = dec[i][w * vis:].reshape(vis // 2, w)
    ny, nc = int(np.sum(rY != dY)), int(np.sum(rC != dC))
    if ny or nc:
        bad.append((i, ny, nc))
print(f"frames {n}: bit-exact {n - len(bad)}/{n}" + (f", first mismatches (frame, luma, chroma samples): {bad[:5]}" if bad else ""))

top = (vis // 16) * 16
m = min(len(dec), len(src))
rows = []
for i in range(m):
    dY, sY = dec[i][:w * vis].reshape(vis, w), src[i][:w * vis].reshape(vis, w)
    dC, sC = dec[i][w * vis:].reshape(vis // 2, w), src[i][w * vis:].reshape(vis // 2, w)
    rows.append((psnr(dY, sY), psnr(dC, sC),
                 psnr(dY[top:], sY[top:]) if top < vis else 0, psnr(dC[top // 2:], sC[top // 2:]) if top < vis else 0))
p = np.mean(rows, axis=0)
print("decoded vs source PSNR: Y %.2f UV %.2f" % (p[0], p[1]) + (" | last MB row: Y %.2f UV %.2f" % (p[2], p[3]) if top < vis else ""))
sys.exit(1 if bad else 0)

#!/usr/bin/env python3
"""Independent verifier for a FrameLock take produced with tests/wine_harness.cpp.

The harness clears frame k to gray G(k) = (53k mod 200) + 28 and logs the (virtualized) QPC value it read at the start
of frame k. For every saved JPEG this checks:
  1. identity : the image is uniformly the gray of exactly one harness frame (no tearing, no blend, no stale frame)
  2. order    : saved frames map to strictly increasing harness frames (no duplicate, no reordering)
  3. no gaps  : consecutive saved frames are consecutive presents of the game while recording (nothing dropped)
  4. timing   : the game's own clock advanced by exactly 1/FPS between consecutive captured frames
                (B(n+1)-B(n) = floor-exact step, i.e. 333333 or 333334 ticks at 30 fps / 10 MHz)
  5. count    : frame_000000..frame_{N-1} contiguous, N == requested
usage: check_take.py <take_dir> <harness_csv> <fpsNum> <fpsDen> <frames>
"""
import sys, os, glob
from PIL import Image

take, csvp, fn, fd, want = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4]), int(sys.argv[5])
rows = [l.strip().split(',') for l in open(csvp) if l.strip()]
freq = int(rows[0][1]); rows = [(int(a), int(b), int(c), int(d)) for a, b, c, d in rows[1:]]
files = sorted(glob.glob(os.path.join(take, 'frame_*.jpg')))
err = []
if len(files) != want: err.append(f'count {len(files)} != {want}')
for i, f in enumerate(files):
    if os.path.basename(f) != f'frame_{i:06d}.jpg': err.append(f'name gap at {f}'); break
grays = []
for f in files:
    im = Image.open(f).convert('L'); px = list(im.get_flattened_data() if hasattr(im, 'get_flattened_data') else im.getdata())
    mn, mx, avg = min(px), max(px), sum(px) / len(px)
    if mx - mn > 6: err.append(f'{os.path.basename(f)} not uniform (min {mn} max {mx}) -> torn/partial frame')
    grays.append(avg)
# map each saved frame to the harness frame index.
# G(k) has period 200, so gray alone is ambiguous: anchor on the first frame the harness logged with isRecording=1
# (the hook sets it at the arming present, so the very next frame is the first one whose clock read was virtual).
# The first capture MUST be exactly that frame and every capture MUST come from a recording row.
rec = [j for j, r in enumerate(rows) if r[3] == 1]
if not rec: err.append('harness never logged isRecording=1')
ks, pos = [], (rec[0] if rec else 0)
for i, g in enumerate(grays):
    hit = None
    for j in range(pos, min(pos + 400, len(rows))):
        if abs(rows[j][2] - g) <= 3: hit = j; break
    if hit is None: err.append(f'frame_{i:06d} gray {g:.1f} matches no later harness frame'); break
    ks.append(hit); pos = hit + 1
if ks and rec and ks[0] != rec[0]: err.append(f'first capture is harness frame {ks[0]}, expected first recording frame {rec[0]}')
if any(rows[k][3] != 1 for k in ks): err.append('a capture maps to a harness frame logged outside recording')
step = lambda n: (n * freq * fd) // fn
gaps = [b - a for a, b in zip(ks, ks[1:])]
if any(x != 1 for x in gaps): err.append(f'non-consecutive harness frames between captures: {sorted(set(gaps))}')
dts = [rows[b][1] - rows[a][1] for a, b in zip(ks, ks[1:])]
exact = [step(n + 1) - step(n) for n in range(len(dts) + 2)]
okset = set(exact)
bad = [(i, d) for i, d in enumerate(dts) if d not in okset]
if bad: err.append(f'{len(bad)} per-frame dt not exactly 1/FPS, first: {bad[:5]} (expected {sorted(okset)} ticks)')
if ks:
    total = rows[ks[-1]][1] - rows[ks[0]][1]
    exp_total = step(len(ks) - 1)
    if abs(total - exp_total) > 1: err.append(f'total game time {total} != {exp_total} ticks')
print(f'frames {len(files)} | harness frames {ks[0] if ks else "-"}..{ks[-1] if ks else "-"} | dt set {sorted(set(dts))} ticks '
      f'(1/FPS = {freq * fd / fn:.2f}) | total {((rows[ks[-1]][1]-rows[ks[0]][1])/freq if ks else 0):.6f}s for {len(ks)-1} steps')
print('INDEPENDENT CHECK:', 'PASS' if not err else 'FAIL')
for e in err: print('  -', e)
sys.exit(1 if err else 0)

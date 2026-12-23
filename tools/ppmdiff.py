#!/usr/bin/env python3
# ppmdiff.py
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
"""Compare PPM screenshots with references: ppmdiff.py OUTDIR REFDIR [NAME...]
   Prints, for each, the differing pixels and their bounding box; exit 1 if any differ.
   With --png, writes NAME-diff.png (differing pixels in red over a dimmed copy)."""
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ppm2png import read_ppm, write_png

args = [a for a in sys.argv[1:] if not a.startswith('--')]
png = '--png' in sys.argv
out, ref = args[0], args[1]
names = args[2:] or sorted(f[:-4] for f in os.listdir(ref) if f.endswith('.ppm'))
bad = 0
for n in names:
    try:
        w1, h1, a = read_ppm(os.path.join(out, n + '.ppm'))
    except OSError:
        print(f'{n}: missing'); bad = 1; continue
    w2, h2, b = read_ppm(os.path.join(ref, n + '.ppm'))
    if (w1, h1) != (w2, h2):
        print(f'{n}: size {w1}x{h1}, reference {w2}x{h2}'); bad = 1; continue
    diff, box = 0, [w1, h1, -1, -1]
    marks = bytearray(a) if png else None
    for i in range(0, len(a), 3):
        if a[i:i + 3] != b[i:i + 3]:
            diff += 1
            p = i // 3; x, y = p % w1, p // w1
            box = [min(box[0], x), min(box[1], y), max(box[2], x), max(box[3], y)]
            if png: marks[i:i + 3] = b'\xff\x00\x00'
        elif png:
            marks[i:i + 3] = bytes(c // 3 for c in a[i:i + 3])
    if diff:
        bad = 1
        print(f'{n}: {diff} pixels differ, in x {box[0]}-{box[2]}, y {box[1]}-{box[3]}')
        if png: write_png(os.path.join(out, n + '-diff.png'), w1, h1, bytes(marks))
    else:
        print(f'{n}: identical')
sys.exit(bad)

#!/usr/bin/env python3
# hostspeed.py
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
"""The same tests as discspeed.bas, run directly on the host (macOS, Linux or Windows),
for comparison: hostspeed.py FOLDER [FILES] [MB]. Same sizes, block sizes, order and
pseudo-random data; deletes what it wrote."""
import os, random, shutil, subprocess, sys, time

d = sys.argv[1]
n = int(sys.argv[2]) if len(sys.argv) > 2 else 10
mb = int(sys.argv[3]) if len(sys.argv) > 3 else 3968
bs = 1 << 20
buf = random.Random(1).randbytes(bs)
t = os.path.join(d, "DiscSpeed")
os.makedirs(t)
print(f"HOST folder {d}, {n} files of {mb} MB")

t0 = time.perf_counter()
for f in range(1, n + 1):
    with open(os.path.join(t, f"F{f}"), "wb", buffering=0) as h:
        for _ in range(mb):
            h.write(buf)
if hasattr(os, "sync"):
    os.sync()
w = time.perf_counter() - t0
print(f"HOST write {n * mb / w:.1f} MB/s ({n * mb} MB in {w:.1f} s)")

name = os.path.join(t, f"F{2 if n > 1 else 1}")
blocks = mb * 256
rng = random.Random(2)
fd = os.open(name, os.O_RDONLY)
N = 20000
t0 = time.perf_counter()
for _ in range(N):
    os.pread(fd, 4096, rng.randrange(blocks) << 12)
r = time.perf_counter() - t0
os.close(fd)
print(f"HOST random 4K {N / r:.0f} reads/s, {r * 1e6 / N:.0f} us each, {N * 4 / 1024 / r:.1f} MB/s")

t0 = time.perf_counter()
with open(os.path.join(t, "F1"), "rb", buffering=0) as h:
    while h.read(bs):
        pass
r = time.perf_counter() - t0
print(f"HOST read {mb / r:.1f} MB/s ({mb} MB in {r:.1f} s)")

s = os.path.join(t, "Small")
os.makedirs(s)
small = buf[:4096]
t0 = time.perf_counter()
for k in range(1, 1001):
    with open(os.path.join(s, f"S{k}"), "wb") as h:
        h.write(small)
c = time.perf_counter() - t0
t0 = time.perf_counter()
for k in range(1, 1001):
    os.remove(os.path.join(s, f"S{k}"))
e = time.perf_counter() - t0
print(f"HOST small files {1000 / c:.0f} saved/s, {1000 / e:.0f} deleted/s")
shutil.rmtree(t)
print("HOST done")

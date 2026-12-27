#!/bin/sh
# iris-typing-mac.sh
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# How far behind typing Iris falls on google.com: 12 keys ("risc os open")
# typed at 5 a second into Google's search box, each starting Google's
# suggestions, and the time from the last key to the last letter showing
# (2026-12-07, Tarmac 5989208: 11.3-11.8 s before; 8.4-8.6 s with RoMac's
# larger code cache and cheaper task switches). For measuring Tarmac's code
# cache and Runway's speed; no pass or fail.
#
#   tests/iris-typing-mac.sh [BIN]      (default build-mac/runway)
#
# DATA is a RoMac data folder with Iris in HardDisc4 (IrisApril2026) and
# Google's consent already answered (default ~/Library/RoMac), cloned (APFS),
# never written. Each run writes to a new directory under /tmp: out (the
# log), shots/*.ppm. RUNWAY_CODE_CACHE etc. pass through.
set -e
bin=${1:-$PWD/build-mac/runway}
data=${DATA:-$HOME/Library/RoMac}
res=${RES:-$PWD/build-mac/RoMac.app/Contents/Resources}
[ -x "$bin" ] || { echo "iris-typing: no $bin" >&2; exit 2; }
[ -d "$data/hd4/IrisApril2026/!Iris" ] || { echo "iris-typing: no Iris in $data" >&2; exit 2; }
[ -x "$res/romac" ] || res=/Applications/RoMac.app/Contents/Resources
d=$(mktemp -d /tmp/rwtype-XXXXXX)
d=$(cd "$d" && pwd -P)
cp -cR "$data" "$d/data"
mkdir -p "$d/shots" "$d/data/hd4/IrisTest"
printf '<html><head><meta http-equiv="refresh" content="0;url=https://www.google.com/"></head><body>to Google</body></html>\n' \
	>"$d/data/hd4/IrisTest/g,faf"
hd="IXFS:\$$(printf %s "$d/data/hd4" | tr / .)"
printf 'Run %s.IrisApril2026.!Iris.!Run --html %s.IrisTest.g\n' "$hd" "$hd" \
	>"$d/data/hd4/!Boot/Choices/Boot/Tasks/ZZIris,feb"
# Iris's window at 820 x 690 on a 1024 x 768 desktop: the search box at 400,312
# (its text at y 300-326, from x 214, in Google's layout of 25 December 2026; it
# moves now and then: look at the last shot if the text "never showed in full")
python3 - >"$d/events" <<'PY'
ev = ["100 click 400 312 0x70"]
keys = [0x2A, 0x2E, 0x3D, 0x50, 0x5F, 0x2F, 0x3D, 0x5F, 0x2F, 0x30, 0x29, 0x53]	# risc os open
for i, k in enumerate(keys):
    ev.append("%.1f key 0x%02X" % (105 + 0.2 * i, k))
t = 104.0
while t <= 130:
    ev.append("%.1f shot s%06.1f" % (t, t))
    t = round(t + 0.1, 1)
ev.append("131 quit")
ev.sort(key=lambda l: float(l.split()[0]))
print("\n".join(ev))
PY
ROMAC_RESOURCES="$res" ROMAC_DATA="$d/data" ROMAC_BIN="$bin" RUNWAY_DISPLAY=builtin ROMAC_DISPLAY=builtin \
RUNWAY_NO_MEDIA=1 RUNWAY_HIRES=0 RUNWAY_EVENTS="$d/events" RUNWAY_SHOTDIR="$d/shots" \
	timeout 200 "$res/romac" >"$d/out" 2>&1 </dev/null || true
# the search box's dark pixels over time: the last change of more than a
# caret's worth is the last letter
python3 - "$d/shots" <<'PY'
import os, sys
d = sys.argv[1]
fs = sorted(f for f in os.listdir(d) if f.endswith('.ppm'))
last = None; changes = []
for f in fs:
    b = open(os.path.join(d, f), 'rb').read(); p = b.split(None, 4); w = int(p[1]); rgb = p[4]
    n = sum(1 for y in range(300, 326) for x in range(214, 740) if sum(rgb[(y * w + x) * 3:(y * w + x) * 3 + 3]) < 300)
    t = float(f[1:-4])
    if last is None or abs(n - last) > 8:
        changes.append((t, n)); last = n
full = max(n for t, n in changes)
if full < 200:
    print("iris-typing: the text never showed in full (%d); see %s" % (full, d)); sys.exit(1)
t_full = min(t for t, n in changes if n >= full - 25)
print("last letter %.1f s after the last key (%s)" % (t_full - 107.2, os.path.dirname(d)))
PY

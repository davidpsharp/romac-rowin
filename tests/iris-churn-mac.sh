#!/bin/sh
# iris-churn-mac.sh
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# How long Iris takes over a fixed amount of JavaScript that goes through a
# lot of different code (tests/iris/jschurn,faf): 600 functions of six kinds,
# each compiled by Iris's JIT, run fifteen times over, with tables laid out
# between. Repeatable, unlike live Google, for measuring Tarmac's code cache
# (how much it throws away and translates again). No pass or fail but the
# page's own check: prints the seconds from blue to green.
#
#   tests/iris-churn-mac.sh [BIN]      (default build-mac/runway)
#
# DATA is a RoMac data folder with Iris in HardDisc4 (IrisApril2026)
# (default ~/Library/RoMac), cloned (APFS), never written. Each run writes
# to a new directory under /tmp: out (the log), shots/*.ppm. TARMAC_* and
# RUNWAY_CODE_CACHE pass through.
set -e
here=$(cd "$(dirname "$0")" && pwd)
bin=${1:-$PWD/build-mac/runway}
data=${DATA:-$HOME/Library/RoMac}
res=${RES:-$PWD/build-mac/RoMac.app/Contents/Resources}
limit=${LIMIT:-400}
[ -x "$bin" ] || { echo "iris-churn: no $bin" >&2; exit 2; }
[ -d "$data/hd4/IrisApril2026/!Iris" ] || { echo "iris-churn: no Iris in $data" >&2; exit 2; }
[ -x "$res/romac" ] || res=/Applications/RoMac.app/Contents/Resources
d=$(mktemp -d /tmp/rwchurn-XXXXXX)
d=$(cd "$d" && pwd -P)
cp -cR "$data" "$d/data"
mkdir -p "$d/shots" "$d/data/hd4/IrisTest"
cp "$here/iris/jschurn,faf" "$d/data/hd4/IrisTest/jschurn,faf"
rm -f "$d/data/hd4/!Boot/Choices/Boot/Tasks/ZZIris,feb"
hd="IXFS:\$$(printf %s "$d/data/hd4" | tr / .)"
printf 'Run %s.IrisApril2026.!Iris.!Run --html %s.IrisTest.jschurn\n' "$hd" "$hd" \
	>"$d/data/hd4/!Boot/Choices/Boot/Tasks/ZZIris,feb"
python3 - "$limit" >"$d/events" <<'PY'
import sys
lim = int(sys.argv[1]); t = 8.0; ev = []
while t < lim:
    ev.append("%.1f shot s%06.1f" % (t, t)); t = round(t + 0.5, 1)
ev.append("%d quit" % lim)
print("\n".join(ev))
PY
# quit early once green or red shows
(
	while sleep 2; do
		f=$(ls "$d/shots" 2>/dev/null | tail -1)
		[ -n "$f" ] || continue
		python3 - "$d/shots/$f" 2>/dev/null <<'PY' && break
import sys
b = open(sys.argv[1], 'rb').read(); p = b.split(None, 4); w = int(p[1]); rgb = p[4]
o = (700 * w + 900) * 3; r, g, bl = rgb[o], rgb[o + 1], rgb[o + 2]
sys.exit(0 if (g > 150 and r < 60 and bl < 60) or (r > 150 and g < 60 and bl < 60) else 1)
PY
	done
	sleep 1
	pkill -x -f "[^ ]*/runway $d/data/RISCOS.IMG.*" 2>/dev/null || pkill -f "runway $d/data/" 2>/dev/null || true
) &
watch=$!
ROMAC_RESOURCES="$res" ROMAC_DATA="$d/data" ROMAC_BIN="$bin" RUNWAY_DISPLAY=builtin ROMAC_DISPLAY=builtin \
RUNWAY_NO_MEDIA=1 RUNWAY_HIRES=0 RUNWAY_EVENTS="$d/events" RUNWAY_SHOTDIR="$d/shots" \
	timeout $((limit + 60)) "$res/romac" >"$d/out" 2>&1 </dev/null || true
kill $watch 2>/dev/null || true
python3 - "$d/shots" <<'PY'
import os, sys
d = sys.argv[1]
blue = green = red = None
for f in sorted(x for x in os.listdir(d) if x.endswith('.ppm')):
    b = open(os.path.join(d, f), 'rb').read(); p = b.split(None, 4); w = int(p[1]); rgb = p[4]
    o = (700 * w + 900) * 3; r, g, bl = rgb[o], rgb[o + 1], rgb[o + 2]
    t = float(f[1:-4])
    if bl > 150 and r < 60 and g < 60 and blue is None: blue = t
    if g > 150 and r < 60 and bl < 60 and green is None: green = t
    if r > 150 and g < 60 and bl < 60 and red is None: red = t
if red is not None:
    print("iris-churn: the page's check failed (%s)" % os.path.dirname(d)); sys.exit(1)
if blue is None or green is None:
    print("iris-churn: no %s (%s)" % ("start" if blue is None else "finish", os.path.dirname(d))); sys.exit(1)
print("churn %.1f s (blue at %.1f s) (%s)" % (green - blue, blue, os.path.dirname(d)))
PY

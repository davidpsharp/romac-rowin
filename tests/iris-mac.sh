#!/bin/sh
# iris-mac.sh
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# Iris (the WebKit browser) under RoMac on macOS, headless, with a pass or
# fail: Iris opens tests/iris/jstest,faf, whose JavaScript is hot enough for
# JavaScriptCore's JIT (Thumb-2 code), and turns the page green (#00c800)
# when its results are right, red when wrong. Anything else (grey: Iris
# didn't start, or the page never ran) fails too. Iris's JIT writes Thumb-2,
# so this is the end-to-end test of Tarmac's Thumb support.
#
#   tests/iris-mac.sh [SECONDS]        (default 240)
#
# Run from the repo root after building build-mac/runway (or set BIN).
# RUNWAY_ENGINE=interpreter|threaded|native picks Tarmac's engine. PAGE is
# another page to open instead (it must turn the page green to pass).
# IRIS is the folder holding !Iris to copy (default: the one on RoMac's own
# disc, ~/Library/RoMac/hd4/Iris, from Iris-May2025-beta.zip). Each run
# writes to a new directory under /tmp (a short path, as RISC OS command
# lines are short): err (the log, with any UNSUPPORTED exits and their
# registers), shots/*.ppm (the screen every 30 s).
set -e
secs=${1:-240}
bin=${BIN:-$PWD/build-mac/runway}
iris=${IRIS:-$HOME/Library/RoMac/hd4/Iris}
[ -x "$bin" ] || { echo "iris-mac: no $bin (build it, or set BIN)" >&2; exit 2; }
[ -d "$iris/!Iris" ] || { echo "iris-mac: no $iris/!Iris (set IRIS)" >&2; exit 2; }
d=$(mktemp -d /tmp/rwiris-XXXXXX)
d=$(cd "$d" && pwd -P)
mkdir -p "$d/data/native" "$d/shots"
# a clone of the disc on APFS (no copy of the data), else a copy
cp -cR assets/hd4 "$d/data/hd4" 2>/dev/null || { rm -rf "${d:?}/data/hd4"; cp -R assets/hd4 "$d/data/hd4"; }
cp assets/RISCOS.IMG assets/nv.bin "$d/data/"
cp assets/native/NativeSupport,ffa "$d/data/native/"
ditto "$iris" "$d/data/hd4/Iris"
mkdir -p "$d/data/hd4/IrisTest"
cp "${PAGE:-tests/iris/jstest,faf}" "$d/data/hd4/IrisTest/jstest,faf"
hd="IXFS:\$$(printf %s "$d/data/hd4" | tr / .)"
t="$d/data/hd4/!Boot/Choices/Boot/Tasks/ZZIris,feb"
printf 'Run %s.Iris.!Iris.!Run --html %s.IrisTest.jstest\n' "$hd" "$hd" >"$t"
i=30
: >"$d/events"
while [ "$i" -le "$secs" ]; do echo "$i shot s$(printf %04d "$i")" >>"$d/events"; i=$((i + 30)); done
# EVENTS: a file of more input for the run, in RUNWAY_EVENTS's format
if [ -n "$EVENTS" ]; then	# merged in time order: the runner takes them in file order
	cat "$EVENTS" >>"$d/events"
	sort -n -s -k1,1 "$d/events" >"$d/events.sorted" && mv "$d/events.sorted" "$d/events"
fi
echo "$((secs + 2)) quit" >>"$d/events"
ROMAC_RESOURCES="$d/data" ROMAC_DATA="$d/data" ROMAC_BIN="$bin" RUNWAY_DISPLAY=builtin \
RUNWAY_NO_MEDIA=1 RUNWAY_HIRES=0 RUNWAY_EVENTS="$d/events" RUNWAY_SHOTDIR="$d/shots" \
	timeout $((secs + 30)) apps/romac/romac >"$d/out" 2>"$d/err" </dev/null || true
grep -a -A5 'UNSUPPORTED' "$d/err" | head -12 || true
last=$(ls "$d/shots"/*.ppm 2>/dev/null | tail -1)
[ -n "$last" ] || { echo "FAIL Iris JIT page: no screenshots ($d)"; exit 1; }
r=$(python3 - "$last" <<'PY'
import sys
d = open(sys.argv[1], 'rb').read()
f = d.split(None, 4)             # P6, width, height, maxval, RGB bytes
w, h, rgb = int(f[1]), int(f[2]), f[4]
g = r = 0
for y in range(h // 8, h * 7 // 8, max(1, h // 16)):
    for x in range(w // 8, w * 7 // 8, max(1, w // 16)):
        o = (y * w + x) * 3
        c = tuple(rgb[o:o + 3])
        g += c == (0, 200, 0)
        r += c == (200, 0, 0)
print('PASS' if g > 4 and g > r else 'RED' if r > 4 else 'NONE')
PY
)
case "$r" in
PASS) echo "PASS Iris JIT page ($d)" ;;
RED) echo "FAIL Iris JIT page: wrong results, the page is red ($d)"; exit 1 ;;
*) echo "FAIL Iris JIT page: never shown (see $d/err and $d/shots)"; exit 1 ;;
esac

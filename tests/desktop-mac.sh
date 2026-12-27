#!/bin/sh
# desktop-mac.sh
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# R3 on macOS: the desktop in Runway's window, booted by tools/romac, with
# tests/apps2.ev's clicks. The eight screenshots must match
# assets/ref-desktop-mac exactly. Run from the repo root after building
# build-mac/runway. Each run writes to a new directory under $TMPDIR.
# The Mac's own volumes are left out (RUNWAY_NO_MEDIA), as their icon bar
# icons would move the ones the clicks aim at. The clicks also assume
# HardDisc4's Apps folder as the reference has it, so the test runs on a
# copy of the disc (a clone, on APFS) without the apps added since: !RiSH,
# in RISC OS on Linux's disc from 1.0.0057.
# Since RoMac shows a Discs icon first on the icon bar, the icons are 46
# pixels further right than in the shared click script: the Apps click moves
# with them, and the shots are compared with assets/ref-desktop-mac (made by
# this test on RoMac 0.1.512; assets/ref-desktop stays for the other hosts).
set -e
d=$(mktemp -d "${TMPDIR:-/tmp}/runway-desktop-mac-XXXXXX")
d=$(cd "$d" && pwd)   # no "//": RISC OS can't name the boot file through it
{ sed 's/^6 click 113 738/6 click 159 738/' tests/apps2.ev; echo "46 quit"; } >"$d/events"
mkdir -p "$d/data/native"
cp -cR assets/hd4 "$d/data/hd4" 2>/dev/null || { rm -rf "$d/data/hd4"; cp -R assets/hd4 "$d/data/hd4"; }
rm -rf "$d/data/hd4/Apps/!RiSH"
cp assets/RISCOS.IMG assets/nv.bin "$d/data/"
cp assets/native/NativeSupport,ffa "$d/data/native/"
ROMAC_RESOURCES="$d/data" ROMAC_DATA="$d/data" \
RUNWAY_NO_MEDIA=1 RUNWAY_HIRES=0 RUNWAY_EVENTS="$d/events" RUNWAY_SHOTDIR="$d" \
	timeout 120 apps/romac/romac --stats >"$d/out" 2>"$d/err" || true
if python3 tools/ppmdiff.py "$d" assets/ref-desktop-mac; then
	echo "PASS desktop on macOS: the 8 screenshots match ($d)"
else
	echo "FAIL desktop on macOS (logs in $d)"
	exit 1
fi

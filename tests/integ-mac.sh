#!/bin/sh
# integ-mac.sh
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# RoMac's integration task (!RoMac's !RunImage, shared with RoWin) on the
# Mac: a file dropped from the Finder onto HardDisc4's Filer window arrives
# on the disc, and so does one with a RISC OS type on its name (Song,af1),
# from outside the home folder, as another RoMac's drag gives. It checks the task still sees macwin.m's files (since 23
# November it looks only for "ready", made after each of them). The Mac's
# discs stay on (RUNWAY_NO_MEDIA would turn the task's folder off too). Run from the
# repo root; RoMac's runway from build-debug (ROMAC_BIN to choose another).
set -e
d=$(mktemp -d "${TMPDIR:-/tmp}/runway-integ-mac-XXXXXX")
d=$(cd "$d" && pwd)
mkdir -p "$d/data/native" "$d/src"
printf 'a file from the Mac\n' > "$d/src/FromMac.txt"
printf 'a Maestro file\n' > "$d/src/Song,af1"
cp -cR assets/hd4 "$d/data/hd4" 2>/dev/null || { rm -rf "$d/data/hd4"; cp -R assets/hd4 "$d/data/hd4"; }
rm -f "$d/data/hd4/FromMac.txt"
cp assets/RISCOS.IMG assets/nv.bin "$d/data/"
cp assets/native/NativeSupport,ffa "$d/data/native/"
cat > "$d/events" <<E
40 key 0x47
41 click 93 735 0x70
45 drop 200 330 $d/src/FromMac.txt
50 drop 200 330 $d/src/Song,af1
57 shot dropped
58 quit
E
ROMAC_BIN=${ROMAC_BIN:-build-debug/runway} ROMAC_RESOURCES="$d/data" ROMAC_DATA="$d/data" \
RUNWAY_HIRES=0 RUNWAY_EVENTS="$d/events" RUNWAY_SHOTDIR="$d" \
	timeout 120 apps/romac/romac >"$d/out" 2>"$d/err" || true
f=$(find "$d/data" -name 'FromMac*' | head -1)
if [ -n "$f" ] && grep -q 'a file from the Mac' "$f"; then
	echo "PASS drop on macOS: the file reached HardDisc4 ($f)"
else
	echo "FAIL drop on macOS (logs in $d)"
	exit 1
fi
f=$(find "$d/data/hd4" -maxdepth 1 -name 'Song*' | head -1)
if [ -n "$f" ] && grep -q 'a Maestro file' "$f" && { case $f in *,af1) true ;; *) xattr -px user.RISC_OS.LoadExec "$f" | grep -qi '^.. F1 FA FF' ;; esac; }; then
	echo "PASS drop of a file with a RISC OS type: it arrived with it ($f)"
else
	echo "FAIL drop of a file with a RISC OS type (logs in $d)"
	exit 1
fi

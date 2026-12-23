#!/bin/sh
# maps-mac.sh
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# /proc/self/maps read in small pieces (100 bytes, alternating between two
# fds from dup) on macOS, where Runway makes the text as it is read: a
# mapping split into 400 pieces gives ~16 KB of map. Passes when the text
# ends at end of file with every line whole and in address order.
# Needs clang (an ARM assembler; no linker: tests/maps/mkelf.py wraps the
# code in a static ELF). Run from the repo root after building build-mac.
set -e
d=$(mktemp -d /tmp/runway-maps-XXXXXX)
clang -target armv7a-linux-gnueabihf -c tests/maps/maps-read.s -o "$d/t.o"
python3 tests/maps/mkelf.py "$d/t.o" "$d/maps-read"
chmod +x "$d/maps-read"
RUNWAY_NO_WINDOW=1 RUNWAY_NO_MEDIA=1 timeout 30 "${BIN:-build-mac/runway}" "$d/maps-read" >"$d/out" 2>"$d/err" && st=0 || st=$?
lines=$(wc -l <"$d/out" | tr -d ' ')
order=$(awk '{split($1,a,"-"); if (prev != "" && a[1] < prev) bad++; prev = a[2]} END {print bad + 0}' "$d/out")
short=$(awk 'length($0) < 40' "$d/out" | wc -l | tr -d ' ')
if [ "$st" = 0 ] && [ "$lines" -ge 400 ] && [ "$order" = 0 ] && [ "$short" = 0 ] && [ "$(tail -c 1 "$d/out" | od -An -c | tr -d ' ')" = '\n' ]; then
	echo "PASS maps ($lines lines)"; rm -rf "$d"
else
	echo "FAIL maps: exit $st, $lines lines, $order out of order, $short short ($d)"; exit 1
fi

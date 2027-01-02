#!/bin/sh
# maps-again-mac.sh
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# Memory mapped again where some was taken away in pieces (tests/maps/again.s):
# every page must be there. Needs clang; run from the repo root, BIN=runway.
d=$(mktemp -d /tmp/runway-again-XXXXXX)
clang -target armv7a-linux-gnueabihf -c tests/maps/again.s -o "$d/t.o" && python3 tests/maps/mkelf.py "$d/t.o" "$d/again" && chmod +x "$d/again" || exit 1
RUNWAY_NO_WINDOW=1 RUNWAY_NO_MEDIA=1 timeout 60 "${BIN:-build/runway}" "$d/again" >"$d/out" 2>"$d/err"; st=$?
if [ "$st" = 0 ]; then echo "PASS maps again"; rm -r "$d"; else echo "FAIL maps again: exit $st ($d)"; tail -3 "$d/err"; exit 1; fi

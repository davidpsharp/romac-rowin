#!/bin/sh
# run.sh
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# More memory files, one after another, than Runway has room for at once,
# without RISC OS: tests/files/run.sh RUNWAY. The program is built first,
# where there's an ARM compiler (debian: gcc-arm-linux-gnueabihf):
#   $CC -O2 -static -marm -march=armv7-a+neon-vfpv4 -Wl,-e,start_arm \
#       -o manyfiles start.S manyfiles.c
# Try it on a build with -DCMAKE_C_FLAGS=-DFILES_EACH=1 too.
fail=0
export RUNWAY_NO_WINDOW=1 RUNWAY_NO_MEDIA=1
for e in native threaded interpreter; do
	out=$("$1" --engine $e "$(dirname "$0")/manyfiles" 6000 2>/dev/null)
	st=$?
	echo "$e: exit $st $out"
	[ $st = 0 ] || fail=1
done
exit $fail

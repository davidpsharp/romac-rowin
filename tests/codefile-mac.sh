#!/bin/sh
# codefile-mac.sh
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# Code in shared files: tests/codefile/pwrite-code.s (changed by pwrite64, not
# through its mapping) and two-tasks.s (two tasks' files in turn over the same
# addresses). Original note for pwrite-code: the new
# code must run, with the file mapped (the current task's) and written while
# its mapping was emptied as at a task switch (a task paged out). See
# tests/codefile/pwrite-code.s. Needs clang (an ARM assembler; no linker:
# tests/maps/mkelf.py wraps the code in a static ELF). On Windows, run the
# same ELF with build-win/runway.exe. Run from the repo root after building.
set -e
d=$(mktemp -d /tmp/runway-codefile-XXXXXX)
fail=0
for t in pwrite-code two-tasks; do
	clang -target armv7a-linux-gnueabihf -c tests/codefile/$t.s -o "$d/$t.o"
	python3 tests/maps/mkelf.py "$d/$t.o" "$d/$t"
	chmod +x "$d/$t"
	for engine in native threaded interpreter; do
		RUNWAY_NO_WINDOW=1 RUNWAY_NO_MEDIA=1 timeout 60 "${BIN:-build-mac/runway}" --engine $engine "$d/$t" \
			>"$d/out" 2>"$d/err" && st=0 || st=$?
		if [ "$st" = 0 ] && grep -q "^PASS" "$d/out"; then
			echo "PASS $t ($engine)"
		else
			echo "FAIL $t ($engine, exit $st): $(cat "$d/out")"; fail=1
		fi
	done
done
[ $fail = 0 ] && rm -r "$d"
exit $fail

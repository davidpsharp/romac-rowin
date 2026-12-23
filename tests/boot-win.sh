#!/bin/sh
# boot-win.sh
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# RoWin stage 1: boot RISCOS.IMG headless on Windows and run PRINT 6*7 from a
# boot-alias Obey file (as tests/run.sh's R2 does on Linux and macOS). Run in
# MSYS2 MINGW64 from the repo root after building build-win.
d=winroot/tmp/runway-boot
mkdir -p $d
printf '10 PRINT 6*7\n' > $d/sum,fd1
printf 'BASIC -quit IXFS:$.tmp.runway-boot.sum\n' > $d/boot,feb
cp assets/nv.bin $d/nv.bin
export RUNWAY_ROOT=$(cygpath -m "$PWD/winroot")
export RISC_OS_Alias_IXFSBoot='Obey IXFS:$.tmp.runway-boot.boot'
export MSYS2_ARG_CONV_EXCL='*'	# MSYS would rewrite /tmp/... into a Windows path
fail=0
for engine in native threaded interpreter; do
	start=$(date +%s.%N)
	timeout 120 build-win/runway.exe --engine $engine assets/RISCOS.IMG --nvram /tmp/runway-boot/nv.bin \
		--abort-on-input </dev/null >$d/out 2>$d/err
	st=$?
	secs=$(awk "BEGIN{printf \"%.2f\", $(date +%s.%N) - $start}")
	if tr -d '\r' < $d/out | grep -q '^ *42$' && [ $st = 117 ]; then
		echo "PASS boot to PRINT 6*7 ($engine, ${secs}s)"
	else
		echo "FAIL boot ($engine, exit $st):"; tail -5 $d/out $d/err; fail=1
	fi
done
exit $fail

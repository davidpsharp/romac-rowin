#!/bin/sh
# robench-win.sh
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# RoWin stage 4: ROBench on Windows, as tests/robench.sh runs it on Linux and
# macOS (a boot-alias Obey file per test, no desktop). tests/robench-win.sh
# [TEST...] (default: the six tests). ENGINE=NAME picks Tarmac's engine.
# Needs winroot/hd4 and winroot/opt/riscos/NativeSupport,ffa; run in MSYS2
# MINGW64 from the repo root after building build-win.
tests=${*:-int.coremark int.crc32 fp.whetstone mem.copy neon.blend os.swi}
d=winroot/tmp/robench
rm -rf $d; mkdir -p $d
cp assets/nv.bin $d/nv.bin
hd4='IXFS:$.hd4'
export RUNWAY_ROOT=$(cygpath -m "$PWD/winroot") MSYS2_ARG_CONV_EXCL='*'
export RISC_OS_IXFS_HardDisc4="$hd4" RISC_OS_Alias_IXFSBoot='Obey IXFS:$.tmp.robench.run'
for t in $tests; do
	cat > $d/run,feb <<OBEY
RMLoad IXFS:\$.opt.riscos.NativeSupport
RMLoad $hd4.TestBed.Modules.VFPSupport
RMLoad $hd4.!Boot.Resources.!System.400.Modules.ARMEABISupport
RMLoad $hd4.TestBed.Modules.SharedULib
Set ROBench\$Dir $hd4.Apps.!ROBench
WimpSlot -min 4096K -max 4096K
<ROBench\$Dir>.robench -q -only $t -o IXFS:\$.tmp.robench.result
OBEY
	rm -f $d/result $d/result,fff
	timeout 300 build-win/runway.exe ${ENGINE:+--engine $ENGINE} assets/RISCOS.IMG --nvram /tmp/robench/nv.bin \
		--abort-on-input </dev/null >$d/out-$t 2>$d/err-$t
	res=""
	for f in $d/result,fff $d/result; do [ -f "$f" ] && res=$f; done
	if [ -n "$res" ]; then
		grep -a "$t" "$res" | head -1
		mv "$res" $d/result-$t
	else
		echo "$t: no result (logs in $d)"; tr -d '\r' < $d/out-$t | tail -c 300; echo
	fi
done

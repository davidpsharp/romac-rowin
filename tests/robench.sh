#!/bin/sh
# robench.sh
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# ROBench under Runway (a boot-alias Obey
# file, no desktop). tests/robench.sh [TEST...] (default: the six tests).
# Extra Runway options in ROMAC_OPTS; another binary in ROMAC_BIN. Run from the repo root: in rol-clean
# (build/runway), or on macOS (build-mac/runway, with no window).
# ROL_ASSETS=DIR takes RISCOS.IMG, hd4, native and nv.bin from DIR (an
# absolute path with no '.' or spaces) instead of assets/.
tests=${*:-int.coremark int.crc32 fp.whetstone mem.copy neon.blend os.swi}
d=$(mktemp -d /tmp/runway-robench-XXXXXX)
bin=build/runway
[ "$(uname)" = Darwin ] && bin=build-mac/runway
bin=${ROMAC_BIN:-$bin}
A=${ROL_ASSETS:-$(pwd)/assets}
ax=$(echo "$A" | tr / .)
hd4="IXFS:\$$ax.hd4"
cp "$A/nv.bin" "$d/nv.bin"
dd=$(echo "$d" | tr / .)
# as a native boot does: NativeSupport first (NOSUPPORT=1 leaves it out;
# NATIVESUPPORT=NAME loads native/NAME instead)
NATIVE=""
if [ -z "$NOSUPPORT" ]; then
	NATIVE="RMLoad IXFS:\$$ax.native.${NATIVESUPPORT:-NativeSupport}"
fi
for t in $tests; do
	cat > "$d/run,feb" <<OBEY
$NATIVE
RMLoad $hd4.TestBed.Modules.VFPSupport
RMLoad $hd4.!Boot.Resources.!System.400.Modules.ARMEABISupport
RMLoad $hd4.TestBed.Modules.SharedULib
Set ROBench\$Dir $hd4.Apps.!ROBench
WimpSlot -min 4096K -max 4096K
<ROBench\$Dir>.robench -q -only $t -o IXFS:\$$dd.result
OBEY
	RISC_OS_IXFS_HardDisc4="$hd4" RISC_OS_Alias_IXFSBoot="Obey IXFS:\$$dd.run" \
		RUNWAY_NO_WINDOW=1 timeout 300 $bin $ROMAC_OPTS "$A/RISCOS.IMG" --nvram "$d/nv.bin" --abort-on-input \
		</dev/null >"$d/out-$t" 2>"$d/err-$t"
	# IXFS keeps the file type in an extended attribute (macOS) or a ,fff
	# suffix
	res=""
	for f in "$d/result,fff" "$d/result"; do [ -f "$f" ] && res=$f; done
	if [ -n "$res" ]; then
		grep -a "$t" "$res" | head -1
		mv "$res" "$d/result-$t"
	else
		r=$(grep -a "^$t " "$d/out-$t" | head -1)
		if [ -n "$r" ]; then echo "$r  (from the screen; no results file)"; else
			echo "$t: no result (logs in $d)"; tail -c 300 "$d/out-$t"; echo; fi
	fi
done

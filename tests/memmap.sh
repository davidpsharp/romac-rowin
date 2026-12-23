#!/bin/sh
# memmap.sh
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# MemMapEntries (RISC OS on Linux 1.0.0053 on): Andy Youll's test program,
# third_party/riscos-linux/tests/programs/memmap.bas, run with no desktop as
# tests/robench.sh runs ROBench. It moves a dynamic area's pages about 4 KB
# at a time with mremap. Prints "memmap ok" and exits 0 when it passes.
# ROL_ASSETS=DIR and ROMAC_BIN as for tests/robench.sh.
d=$(mktemp -d /tmp/runway-memmap-XXXXXX)
bin=build/runway
[ "$(uname)" = Darwin ] && bin=build-mac/runway
bin=${ROMAC_BIN:-$bin}
A=${ROL_ASSETS:-$(pwd)/assets}
ax=$(echo "$A" | tr / .)
hd4="IXFS:\$$ax.hd4"
dd=$(echo "$d" | tr / .)
cp "$A/nv.bin" "$d/nv.bin"
cp third_party/riscos-linux/tests/programs/memmap.bas "$d/memmap,fd1"
cat > "$d/run,feb" <<OBEY
RMLoad IXFS:\$$ax.native.NativeSupport
RMLoad $hd4.TestBed.Modules.MemMapEntries
BASIC -quit IXFS:\$$dd.memmap
OBEY
RISC_OS_IXFS_HardDisc4="$hd4" RISC_OS_Alias_IXFSBoot="Obey IXFS:\$$dd.run" \
	RUNWAY_NO_WINDOW=1 timeout 120 $bin $ROMAC_OPTS "$A/RISCOS.IMG" --nvram "$d/nv.bin" --abort-on-input \
	</dev/null >"$d/out" 2>"$d/err"
if grep -aq 'memmap ok' "$d/out"; then
	echo "PASS memmap ($d)"
else
	echo "FAIL memmap (logs in $d)"; tail -c 400 "$d/out"; echo
	grep -a -E 'ENOSYS|mremap|mincore' "$d/err" | sort | uniq -c | head
	exit 1
fi

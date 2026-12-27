#!/bin/sh
# media-win.sh
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# RoWin: the PC's drives for RISC OS (win/media.c): /riscos/mediactl/discs
# lists them, and IXFS:$.riscos.media.NAME catalogues the drive itself,
# with the files Windows keeps locked (pagefile.sys) listed as files, as
# Linux would show them, not as missing objects (which stops the Filer).
d=winroot/tmp/runway-media
rm -rf $d; mkdir -p $d; cp assets/nv.bin $d/
export RUNWAY_ROOT=$(cygpath -m "$PWD/winroot") MSYS2_ARG_CONV_EXCL='*'
# C:'s name for RISC OS, as win/media.c makes it (its label, else Drive_C)
cat > $d/boot,feb <<'OBEY'
RMLoad IXFS:$.opt.riscos.NativeSupport
Echo EX start
Ex IXFS:$.riscos.media.<Media$First>
Echo EX end
OBEY
name=$(cmd /c vol C: </dev/null 2>/dev/null | tr -d '\r' | sed -n 's/.*drive C is \(.*\)/\1/p' | tr -c 'A-Za-z0-9_\n-' '_' | sed 's/__*/_/g; s/_$//')
[ -n "$name" ] || name=Drive_C
export RISC_OS_Media_First="$name" RISC_OS_Alias_IXFSBoot='Obey IXFS:$.tmp.runway-media.boot'
timeout 25 build-win/runway.exe assets/RISCOS.IMG --nvram /tmp/runway-media/nv.bin </dev/null >$d/out 2>$d/err
list=$(tr '\n' ' ' < winroot/riscos/mediactl/discs 2>/dev/null)
ex=$(tr -d '\r' < $d/out | sed -n '/^EX start/,/^EX end/p')
if echo "$list" | grep -q "$name" && echo "$ex" | grep -q "^Windows  *DWR/" && ! echo "$ex" | grep -q DEADDEAD; then
	echo "PASS drives ($list; $name catalogued, $(echo "$ex" | grep -c .) lines)"
else
	echo "FAIL drives (list: $list; wanted $name)"; echo "$ex" | head -20; exit 1
fi

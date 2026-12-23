#!/bin/sh
# cmd-win.sh
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# RoWin: Windows commands from RISC OS (*Linux, through /riscos/cmd: win/cmd.c).
# (LinuxShell, from HardDisc4 (winroot/hd4), provides *Linux.) Passes if *Linux runs a Windows command and RISC OS shows its output.
d=winroot/tmp/runway-cmd
rm -rf $d; mkdir -p $d; cp assets/nv.bin $d/nv.bin
cat > $d/boot,feb <<'OBEY'
RMLoad IXFS:$.opt.riscos.NativeSupport
RMLoad IXFS:$.hd4.TestBed.Modules.LinuxShell
Echo CMD start
Linux echo hello from %USERNAME%'s Windows
Echo CMD after
OBEY
export RUNWAY_ROOT=$(cygpath -m "$PWD/winroot") MSYS2_ARG_CONV_EXCL='*'
export RISC_OS_Alias_IXFSBoot='Obey IXFS:$.tmp.runway-cmd.boot'
# (no --abort-on-input: *Linux looks at the keyboard, for Escape, while it waits)
timeout 25 build-win/runway.exe assets/RISCOS.IMG --nvram /tmp/runway-cmd/nv.bin </dev/null >$d/out 2>$d/err
st=$?
tr -d '\r' < $d/out | grep -a -A3 "^CMD start" | head -5
if tr -d '\r' < $d/out | grep -q -a "^hello from .*'s Windows"; then echo "PASS commands (exit $st)"; else
	echo "FAIL commands (exit $st; logs in $d)"; tail -n 5 $d/err; ls winroot/riscos/cmd 2>/dev/null; exit 1; fi

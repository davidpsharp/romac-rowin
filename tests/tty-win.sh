#!/bin/sh
# tty-win.sh
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# RoWin: a terminal job (RiSH's) through /riscos/cmd, with RoWin running:
# this script plays RISC OS's part (NAME.req "@tty", NAME.in, NAME.size) and
# checks what the Windows shell shows in NAME.out and its status in NAME.rc.
# Run after tests/cmd-win.sh (it uses that test's boot files).
c=winroot/riscos/cmd; d=winroot/tmp/runway-cmd
[ -f $d/boot,feb ] || { echo "run tests/cmd-win.sh first"; exit 2; }
rm -f $c/t1.*
export RUNWAY_ROOT=$(cygpath -m "$PWD/winroot") MSYS2_ARG_CONV_EXCL='*' RISC_OS_Alias_IXFSBoot='Obey IXFS:$.tmp.runway-cmd.boot'
timeout 40 build-win/runway.exe assets/RISCOS.IMG --nvram /tmp/runway-cmd/nv.bin </dev/null >$d/tty-out 2>$d/tty-err &
sleep 6
printf '@tty 80 25 xterm\n' > $c/t1.req
sleep 5
printf 'Write-Output ("sum=" + (6*7))\r' > $c/t1.in
sleep 4
printf '40 20' > $c/t1.size
sleep 1
# (the console's own size: PowerShell's $Host.UI.RawUI can give the old one)
printf 'Write-Output "now $([Console]::WindowWidth)x$([Console]::WindowHeight)"\rexit 3\r' >> $c/t1.in
sleep 6
out=$(sed 's/\x1b\[[0-9;?]*[a-zA-Z]//g; s/\x1b\][^\x07]*\x07//g' $c/t1.out | tr -d '\r')
rc=$(cat $c/t1.rc 2>/dev/null)
wait
if echo "$out" | grep -q "^sum=42" && echo "$out" | grep -q "^now 40x20" && [ "$rc" = 3 ]; then
	echo "PASS terminal (PowerShell in a pseudo console: typed, resized, exit 3)"
else
	echo "FAIL terminal (rc $rc)"; echo "$out" | tail -n 8; exit 1
fi

#!/bin/sh
# rish-win.sh
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# RoWin: RiSH on the desktop runs a Windows shell. RiSH is started at boot,
# `dir` typed into it, and the shot checked by eye (rish-typed.ppm); passes
# if RiSH wrote what was typed to the job and the shell's output came back.
# RUNWAY_RISH_SHELL=cmd tries Command Prompt (RoWin's RiSHShell setting, put
# back afterwards).
#
# Starting RiSH from a boot task trips a bug in RISC OS on Linux's
# !DiscIcon.!Run (HardDisc4 1.0.0054-0072): its Filer_Run of !NetWatch uses
# <Obey$Dir>, which RiSH's !Run has changed by then, so an error box ("...
# !RiSH.^.!NetWatch.!Run not found") takes the keyboard. Return clears it
# first.
d=winroot/tmp/rish; c=winroot/riscos/cmd
mkdir -p $d; cp assets/nv.bin $d/; rm -f $d/*.ppm "${c:?}"/*
task='winroot/hd4/!Boot/Choices/Boot/Tasks/ZZRiSH,feb'
printf 'Filer_Run <IXFS$HardDisc4>.Apps.!RiSH\n' > "$task"
printf '36 shot before\n37 key 0x47\n38 click 500 300 0x70\n40 key 0x3E\n40.2 key 0x2E\n40.4 key 0x2A\n40.6 key 0x47\n46 shot rish-typed\n47 quit\n' > $d/events
export MSYS2_ARG_CONV_EXCL='*'	# (reg's /v and the guest's paths as they are)
old=
if [ "$RUNWAY_RISH_SHELL" = cmd ]; then
	old=$(reg query 'HKCU\Software\RoWin' /v RiSHShell 2>/dev/null | awk '/RiSHShell/ {print $3}')
	reg add 'HKCU\Software\RoWin' /v RiSHShell /t REG_DWORD /d 1 /f >/dev/null
fi
export RUNWAY_ROOT=$(cygpath -m "$PWD/winroot") RISC_OS_IXFS_HardDisc4='IXFS:$.hd4' RISC_OS_Alias_IXFSBoot='Obey IXFS:$.opt.riscos.NativeBoot'
export RUNWAY_HEADLESS=$(cygpath -m "$PWD/$d") RUNWAY_HEADLESS_SCRIPT=$d/events RUNWAY_HEADLESS_INTERVAL=0 RUNWAY_HEADLESS_SECS=50 RUNWAY_SOUND_SILENT=1
timeout 90 build-win/runway.exe assets/RISCOS.IMG --highmem --nvram /tmp/rish/nv.bin </dev/null >$d/out 2>$d/err
rm -f "$task"
if [ "$RUNWAY_RISH_SHELL" = cmd ]; then
	if [ -n "$old" ]; then reg add 'HKCU\Software\RoWin' /v RiSHShell /t REG_DWORD /d $(($old)) /f >/dev/null
	else reg delete 'HKCU\Software\RoWin' /v RiSHShell /f >/dev/null 2>&1; fi
fi
in=$(cat $c/*.in 2>/dev/null | tr -d '\r')
out=$(cat $c/*.out 2>/dev/null | sed 's/\x1b\[[0-9;?]*[a-zA-Z]//g; s/\x1b\][^\x07]*\x07//g' | tr -d '\r')
want="PS "; [ "$RUNWAY_RISH_SHELL" = cmd ] && want="Microsoft Windows"
if [ "$in" = dir ] && echo "$out" | grep -q "^$want" && echo "$out" | grep -q -i "dir"; then
	echo "PASS RiSH (${RUNWAY_RISH_SHELL:-powershell}): typed dir; shot $d/rish-typed.ppm"
else
	echo "FAIL RiSH: typed '$in'"; echo "$out" | head -5; exit 1
fi

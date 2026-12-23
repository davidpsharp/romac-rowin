#!/bin/sh
# beep-win.sh
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# RoWin: the desktop's beep. Boots the desktop headless (as tests/desktop-win.sh),
# then presses F12 and Ctrl-G at the command line, and checks that the sound
# RISC OS sends has the beep in it (with "task": VDU7 in BASIC in a task
# window instead, tests/taskbeep.ev) (RUNWAY_SOUND_DUMP; nothing played).
d=winroot/tmp/beep
rm -rf $d; mkdir -p $d; cp assets/nv.bin $d/nv.bin
if [ "$1" = task ]; then cp tests/taskbeep.ev $d/events; else
cat > $d/events <<EV
20 key 0x0C
22 down 0x3B
22.1 key 0x40
22.2 up 0x3B
23 shot cmdline
24 down 0x3B
24.1 key 0x40
24.2 up 0x3B
27 quit
EV
fi
export RUNWAY_ROOT=$(cygpath -m "$PWD/winroot") MSYS2_ARG_CONV_EXCL='*'
export RISC_OS_IXFS_HardDisc4='IXFS:$.hd4' RISC_OS_Alias_IXFSBoot='Obey IXFS:$.opt.riscos.NativeBoot'
export RUNWAY_HEADLESS=$(cygpath -m "$PWD/$d") RUNWAY_HEADLESS_SCRIPT=$d/events RUNWAY_HEADLESS_INTERVAL=0
export RUNWAY_SOUND_SILENT=1 RUNWAY_SOUND_LOG=1 RUNWAY_SOUND_DUMP=$(cygpath -m "$PWD/$d/dump.raw")
timeout 120 build-win/runway.exe assets/RISCOS.IMG --highmem --nvram /tmp/beep/nv.bin </dev/null >$d/out 2>$d/err
peak=$(od -An -v -td2 -w2 $d/dump.raw 2>/dev/null | tr -d ' -' | sort -n | tail -1)
grep "sound:" $d/err | grep -v "peak 0)" | head -5
echo "beep: dump $(stat -c %s $d/dump.raw 2>/dev/null || echo 0) bytes, peak ${peak:-none}"

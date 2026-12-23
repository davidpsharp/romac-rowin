#!/bin/sh
# window-win.sh
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# RoWin stage 3: tests/desktop-win.sh's run in the window (RUNWAY_WINDOW=quiet:
# it doesn't take the keyboard), with a "wshot" of what the window shows
# after each screenshot. Needs a signed-in desktop: run it there (from SSH,
# tests/window-win-remote.sh starts it in the console session).
d=winroot/tmp/window
rm -rf $d; mkdir -p $d
{ sed 's/^\([0-9.]*\) shot \(.*\)$/\1 shot \2\n\1 wshot w-\2/' tests/apps2.ev; } >$d/events
cp assets/nv.bin $d/nv.bin
[ -d 'winroot/hd4/Apps/!RiSH' ] && mv 'winroot/hd4/Apps/!RiSH' winroot/RiSH.aside
export RUNWAY_ROOT=$(cygpath -m "$PWD/winroot") MSYS2_ARG_CONV_EXCL='*'
export RUNWAY_NO_MEDIA=1	# (no PC drives on the icon bar: the reference has none)
export RISC_OS_IXFS_HardDisc4='IXFS:$.hd4' RISC_OS_Alias_IXFSBoot='Obey IXFS:$.opt.riscos.NativeBoot'
export RUNWAY_WINDOW=quiet RUNWAY_HEADLESS=$(cygpath -m "$PWD/$d") RUNWAY_HEADLESS_SCRIPT=$d/events
export RUNWAY_HEADLESS_SECS=${DESKTOP_SECS:-50}
timeout 200 build-win/runway.exe assets/RISCOS.IMG --highmem --nvram /tmp/window/nv.bin </dev/null >$d/out 2>$d/err
st=$?
[ -d winroot/RiSH.aside ] && mv winroot/RiSH.aside 'winroot/hd4/Apps/!RiSH'
echo "exit $st ($(ls $d/s0*.ppm 2>/dev/null | wc -l) shots, $(ls $d/w-*.ppm 2>/dev/null | wc -l) of the window, in $d)" | tee $d/result

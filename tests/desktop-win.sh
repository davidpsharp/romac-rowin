#!/bin/sh
# desktop-win.sh
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# RoWin stage 2: the desktop headless (RoWin's own front end, engine/win/kvm.c),
# booted as native init boots it (NativeBoot loads NativeSupport, then
# HardDisc4's !Boot), with tests/apps2.ev's clicks, as tests/desktop.sh does on
# Linux and macOS. Needs winroot/opt/riscos/{NativeBoot,feb,NativeSupport,ffa}
# and winroot/hd4 (HardDisc4). Run in MSYS2 MINGW64 from the repo root; the
# eight screenshots land in winroot/tmp/desktop (compare with tools/ppmdiff.py
# against assets/ref-desktop, on a machine with Python).
d=winroot/tmp/desktop
rm -rf $d; mkdir -p $d
# the clicks assume HardDisc4's Apps folder as the reference has it, without
# the apps added since (!RiSH), as tests/desktop-mac.sh does
[ -d 'winroot/hd4/Apps/!RiSH' ] && mv 'winroot/hd4/Apps/!RiSH' winroot/RiSH.aside
cp assets/nv.bin $d/nv.bin
export RUNWAY_ROOT=$(cygpath -m "$PWD/winroot")
export MSYS2_ARG_CONV_EXCL='*'
export RUNWAY_NO_MEDIA=1	# (no PC drives on the icon bar: the reference has none)
export RISC_OS_IXFS_HardDisc4='IXFS:$.hd4'
export RISC_OS_Alias_IXFSBoot='Obey IXFS:$.opt.riscos.NativeBoot'
export RUNWAY_HEADLESS=$(cygpath -m "$PWD/$d") RUNWAY_HEADLESS_SCRIPT=tests/apps2.ev
export RUNWAY_HEADLESS_INTERVAL=10 RUNWAY_HEADLESS_SECS=${DESKTOP_SECS:-50}
timeout 200 build-win/runway.exe ${ENGINE:+--engine $ENGINE} assets/RISCOS.IMG --highmem \
	--nvram /tmp/desktop/nv.bin </dev/null >$d/out 2>$d/err
st=$?
[ -d winroot/RiSH.aside ] && mv winroot/RiSH.aside 'winroot/hd4/Apps/!RiSH'
echo "exit $st ($(ls $d/s0*.ppm 2>/dev/null | wc -l) of 8 screenshots, in $d)"

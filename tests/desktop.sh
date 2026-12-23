#!/bin/sh
# desktop.sh
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# R3: the desktop under runway-headless, booted as native init boots it (NativeBoot
# loads NativeSupport, then HardDisc4's !Boot), with tests/apps2.ev's clicks.
# The eight screenshots must match assets/ref-desktop exactly.
# Run in rol-clean from the repo root, after building Runway and runway-headless.
# Each run writes to a new directory under /tmp, named on the last line.
set -e
d=$(mktemp -d /tmp/runway-desktop.XXXXXX)
mkdir -p /opt/riscos
cp assets/native/NativeBoot,feb assets/native/NativeSupport,ffa /opt/riscos/
cp assets/nv.bin "$d/nv.bin"
hd4="IXFS:\$$(pwd | tr / .).assets.hd4"
RISC_OS_IXFS_HardDisc4="$hd4" RISC_OS_Alias_IXFSBoot='Obey IXFS:$.opt.riscos.NativeBoot' \
	timeout 200 build/runway-headless -o "$d" -i 10 -t "${DESKTOP_SECS:-50}" -e tests/apps2.ev -- \
	build/runway --stats assets/RISCOS.IMG --highmem --nvram "$d/nv.bin" >"$d/out" 2>"$d/err" || true
if python3 tools/ppmdiff.py "$d" assets/ref-desktop; then
	echo "PASS desktop: the 8 screenshots match ($d)"
else
	echo "FAIL desktop (logs in $d)"
	exit 1
fi

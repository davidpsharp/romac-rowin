#!/bin/sh
# updates-button-win.sh
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# tests/updates-button-mac.sh in the packaged RoWin (dist/RoWin, made by
# tools/package-rowin.sh): Configure's Updates by its own buttons. Run on the
# PC in MSYS2 MINGW64 from the repo root, signed in, with the network.
# ROWIN=another RoWin.exe, HD4=another HardDisc4.
set -u
d=$(mktemp -d /tmp/runway-updates-win-XXXXXX); w=$(cygpath -w "$d"); x=${ROWIN:-dist/RoWin/RoWin.exe}
mkdir -p $d/data
go() {	# SCRIPT SECS
	RUNWAY_DATA="$w\\data" RUNWAY_WINDOW=quiet RUNWAY_NO_MEDIA=1 RUNWAY_HIRES=0 RUNWAY_ALLOW_UNTESTED=0 RUNWAY_HEADLESS="$w" \
	RUNWAY_HEADLESS_SCRIPT="$w\\$1" RUNWAY_HEADLESS_SECS=$2 timeout $(($2 + 40)) "$x" </dev/null >>$d/out 2>&1
}
echo '15 quit' > $d/first; go first 20	# (its first start copies RISC OS and the disc)
h=$d/data/riscos/HardDisc4
if [ -n "${HD4:-}" ]; then mv $h $d/app-disc; cp -r "$HD4" $h; fi
printf 'riscos-rom 9.99-1\nriscos-support 9.0.0001-1\nriscos-harddisc 1.0.0001-1\n' > $d/data/updates/installed
mkdir -p "$h/!Boot/Choices/Boot/Tasks"
echo 'Filer_Run <Boot$Dir>.Resources.Configure.!ROLUpdate' > "$h/!Boot/Choices/Boot/Tasks/zzUpdates,feb"
cp tests/updates-button.ev $d/events; go events 112
want=$(awk '$1 == "riscos-harddisc" { print $2 }' $d/data/updates/lists/tested 2>/dev/null)
got=$(awk '$1 == "riscos-harddisc" { print $2 }' $d/data/updates/installed)
if [ -n "$want" ] && [ "$want" = "$got" ]; then
	echo "PASS Updates' buttons: Install put riscos-harddisc $got in ($d)"
else
	echo "FAIL Updates' buttons: riscos-harddisc is $got, the tested one is ${want:-not known: no check was made} (pictures and logs in $d)"
	exit 1
fi

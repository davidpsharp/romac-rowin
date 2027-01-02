#!/bin/sh
# updates-button-mac.sh
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# Configure's Updates in RoMac, by its own buttons: Check for updates, then
# Install updates. The disc's Updates chooses the commands it sends, and new
# versions of it have changed them (0.2.2's RoWin didn't know one, so Install
# did nothing), so the updater's own tests aren't enough. riscos-harddisc is
# said to be an old version, so there is always something to install (the
# app itself brings the other two up to its own at the start). Passes if
# the tested version is what's installed afterwards. Needs the network. Run
# from the repo root (without RUNWAY_NO_MEDIA, which leaves RISC OS's
# commands out too); ROMAC_BIN=another runway, HD4=another HardDisc4.
set -e
d=$(mktemp -d "${TMPDIR:-/tmp}/runway-updates-mac-XXXXXX")
d=$(cd "$d" && pwd)
mkdir -p "$d/data/native" "$d/data/updates"
h=${HD4:-assets/hd4}
cp -cR "$h" "$d/data/hd4" 2>/dev/null || { rm -rf "$d/data/hd4"; cp -R "$h" "$d/data/hd4"; }
cp assets/RISCOS.IMG assets/nv.bin "$d/data/"
cp assets/native/NativeSupport,ffa "$d/data/native/"
printf 'riscos-rom 9.99-1\nriscos-support 9.0.0001-1\nriscos-harddisc 1.0.0001-1\n' > "$d/data/updates/installed"
cp "$d/data/updates/installed" "$d/before"
echo 'Filer_Run <Boot$Dir>.Resources.Configure.!ROLUpdate' > "$d/data/hd4/!Boot/Choices/Boot/Tasks/zzUpdates,feb"
sed 's/^ *//' tests/updates-button.ev > "$d/events"
RUNWAY_HIRES=0 RUNWAY_ALLOW_UNTESTED=0 RUNWAY_EVENTS="$d/events" RUNWAY_SHOTDIR="$d" ROMAC_DATA="$d/data" \
	timeout 150 apps/romac/romac >"$d/out" 2>"$d/err" || true
want=$(awk '$1 == "riscos-harddisc" { print $2 }' "$d/data/updates/lists/tested" 2>/dev/null || true)
got=$(awk '$1 == "riscos-harddisc" { print $2 }' "$d/data/updates/installed")
if [ -n "$want" ] && [ "$want" = "$got" ]; then
	echo "PASS Updates' buttons: Install put riscos-harddisc $got in ($d)"
else
	echo "FAIL Updates' buttons: riscos-harddisc is $got, the tested one is ${want:-not known: no check was made} (pictures and logs in $d)"
	exit 1
fi

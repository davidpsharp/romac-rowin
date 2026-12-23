#!/bin/sh
# menus-win.sh
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# RoWin as an app (RoWin.exe, its data folder RUNWAY_DATA), on the SSH
# session's hidden desktop: RoMac's window features that a script can reach.
#   - full screen's 4-second hint (window shots during and after it)
#   - SocketKVM protocol 3: RISC OS's LEDs reported (Num Lock kept on), and
#     the mouse captured while RISC OS's pointer is off (BASIC's MOUSE OFF
#     at the F12 command line) and let go when it's back
#   - Restart RISC OS: a new RoWin; the last log kept as rowin.previous.log,
#     the new one's header saying it was a restart
# DATA=a data folder to copy (default /tmp/app, from tests/update-win.sh's
# kind of run: riscos\HardDisc4, RISCOS.IMG, opt\riscos).
set -u
export MSYS2_ARG_CONV_EXCL='*'
src=${DATA:-/tmp/app}
d=/tmp/menus; rm -rf $d; cp -r $src $d; rm -rf $d/shots; mkdir -p $d/shots
# key numbers: F12 &0C, Return &47, space &5F; letters as RISC OS's
k() { for c in "$@"; do echo "$t key $c"; t=$(echo "$t + 0.15" | bc); done; }
t=40
{
	echo "30 full"
	echo "31 wbar hint-on"
	echo "37 wbar hint-off"
	echo "38 full"
	# F12, "basic" Return, "mouse off" Return
	k 0x0C 0x52 0x3C 0x3E 0x2E 0x50 0x47
	t=$(echo "$t + 2" | bc)
	k 0x54 0x2F 0x2D 0x3E 0x29 0x5F 0x2F 0x2C 0x2C 0x47
	t=$(echo "$t + 3" | bc); echo "$t shot mouse-off"
	t=$(echo "$t + 1" | bc)
	k 0x54 0x2F 0x2D 0x3E 0x29 0x5F 0x2F 0x53 0x47
	t=$(echo "$t + 3" | bc); echo "$t shot mouse-on"
	t=$(echo "$t + 2" | bc); echo "$t restart"
} > $d/events
RUNWAY_DATA=$(cygpath -w $d) RUNWAY_WINDOW=quiet RUNWAY_HEADLESS=$(cygpath -m $d/shots) RUNWAY_HEADLESS_SCRIPT=$(cygpath -m $d/events) \
	RUNWAY_HEADLESS_SECS=90 RUNWAY_HEADLESS_INTERVAL=0 RUNWAY_SOUND_SILENT=1 RUNWAY_NO_MEDIA=1 \
	RUNWAY_TEST_CAPTURE=1 RUNWAY_LED_LOG=1 RUNWAY_POINTER_LOG=1 timeout 120 build-win/RoWin.exe </dev/null
# the restarted RoWin: its own run (the same script and time) ends by itself
for i in $(seq 1 60); do grep -q "Restart RISC OS" $d/rowin.log 2>/dev/null && break; sleep 2; done
sleep 30
fail=0
check() { if eval "$2"; then echo "PASS $1"; else echo "FAIL $1"; fail=1; fi; }
L=$d/rowin.previous.log
check "full screen: the hint shown, then gone" "[ -s $d/shots/hint-on.ppm ] && [ -s $d/shots/hint-off.ppm ] && ! cmp -s $d/shots/hint-on.ppm $d/shots/hint-off.ppm"
check "protocol 3: RISC OS's LEDs reported" "grep -q \"RISC OS's LEDs\" $L"
check "a game's MOUSE OFF captures the mouse" "grep -q 'the mouse is captured' $L"
check "MOUSE ON lets it go" "grep -q 'the mouse is let go' $L"
check "Restart RISC OS: the old log kept, ending in the restart" "grep -q 'restarting RISC OS' $L"
check "the new RoWin's header says it's a restart" "head -1 $d/rowin.log | grep -q '(Restart RISC OS)'"
check "the new RoWin booted (its screen mode)" "grep -q 'screen: mode' $d/rowin.log"
# the restarted one: only a RoWin.exe from this build folder, never another
# RoWin running on the PC (its user's own)
powershell -NoProfile -Command "Get-Process RoWin -ErrorAction SilentlyContinue | Where-Object { \$_.Path -eq '$(cygpath -w "$PWD/build-win/RoWin.exe")' } | Stop-Process -Force" >/dev/null 2>&1
exit $fail

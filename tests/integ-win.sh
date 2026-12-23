#!/bin/sh
# integ-win.sh
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# RoWin's host integration (engine/win/integ.c with HardDisc4's !RoWin
# task), in two scripted runs:
#  1. Windows's clipboard text ("£" included) pasted into a new Edit window
#     with Ctrl-V, then Edit's select all and copy (Ctrl-A, Ctrl-C) put back
#     on Windows's clipboard;
#  2. a file copied in Windows (Set-Clipboard -Path) pasted into HardDisc4's
#     Filer window, then dragged out past the window's edge: the Filer's
#     copy arrives in riscos\host\out\1 (a test can't hold a real button,
#     so the Windows drag itself isn't made); a drag on the backdrop (a
#     selection box) stays in RISC OS;
#  3. never losing a file (a 25 GB file dragged out and back was left 4 GB,
#     24 November 2026): pasted into its own Filer window, HardDisc4's file
#     isn't copied over itself; a file of 4 GB or more, and a copy RoWin
#     made for a drag out, aren't given to RISC OS at all.
# The overlay goes on winroot's HardDisc4 first, as win/app.c lays it.
# Uses the clipboard of the session it runs in (over SSH, not the desktop's).
cd "$(dirname "$0")/.." || exit 2
o='winroot/hd4/!Boot'; mkdir -p "$o/Resources/!RoWin"
cp -r 'apps/rowin/hd4-overlay/always/!Boot/.' "$o/"
cp 'apps/romac/hd4-overlay/always/!Boot/Resources/!RoMac/!Run,feb' \
   'apps/romac/hd4-overlay/always/!Boot/Resources/!RoMac/!RunImage,ffb' "$o/Resources/!RoWin/"
d=winroot/tmp/integ; rm -rf $d; mkdir -p $d/src; cp assets/nv.bin $d/
printf 'a file from Windows\r\n' > $d/src/FromPC.txt
rm -f winroot/hd4/FromPC.txt
export RUNWAY_ROOT=$(cygpath -m "$PWD/winroot") MSYS2_ARG_CONV_EXCL='*' RISC_OS_IXFS_HardDisc4='IXFS:$.hd4' \
	RISC_OS_Alias_IXFSBoot='Obey IXFS:$.opt.riscos.NativeBoot' RUNWAY_NO_MEDIA=1 RUNWAY_WINDOW=quiet \
	RUNWAY_HEADLESS=$(cygpath -m "$PWD/$d") RUNWAY_HEADLESS_INTERVAL=0 RUNWAY_SOUND_SILENT=1
run() {	# run EVENTS SECS
	RUNWAY_HEADLESS_SCRIPT=$1 RUNWAY_HEADLESS_SECS=$2 timeout 100 build-win/runway.exe assets/RISCOS.IMG \
		--highmem --nvram /tmp/integ/nv.bin </dev/null >>$d/out 2>>$d/err
}
fail=0
# 1: the Apps window, !Edit, a new text window from its icon bar icon
powershell -NoProfile -Command "Set-Clipboard -Value ('Hello from Windows ' + [char]0xA3 + '5')"
cat > $d/ev1 <<'E'
40 key 0x47
41 click 113 735 0x70
43 click 48 380 0x70
43.1 click 48 380 0x70
46 click 905 735 0x70
48 paste
49.5 shot pasted
50 down 0x3B
50.1 key 0x3C
50.2 key 0x50
50.3 up 0x3B
52 quit
E
run $d/ev1 60
back=$(powershell -NoProfile -Command "\$c = (Get-Clipboard) -join '|'; \$c + ' ' + [int]\$c[19]")
# (the console shows the £ as it likes: its code, 163, is what counts)
case "$back" in "Hello from Windows "*"5 163") ok=1 ;; *) ok= ;; esac
if [ -n "$ok" ]; then
	echo "PASS clipboard: into Edit and back ($back)"
else
	echo "FAIL clipboard: Windows has '$back'"; fail=1
fi
# 2: HardDisc4's window, focused; the file pasted; dragged out; a box
powershell -NoProfile -Command "Set-Clipboard -Path (Resolve-Path $d/src/FromPC.txt)"
cat > $d/ev2 <<'E'
40 key 0x47
41 click 46 735 0x70
44 click 300 440 0x70
45 paste
48 shot pasted-file
49 move 48 365
49.2 down 0x70
49.5 move 200 380
49.8 move 600 400
50 move 1023 420
50.1 dragout 0x70
53 up 0x70
54 move 200 300
54.2 down 0x70
54.5 move 500 450
54.8 move 900 600
55 move 1023 650
55.1 dragout 0x70
56.5 up 0x70
58 quit
E
run $d/ev2 65
if [ -f winroot/hd4/FromPC.txt ]; then echo "PASS paste: a copied file into a Filer window"; else echo "FAIL paste: no FromPC.txt in HardDisc4"; fail=1; fi
# (the next drag out empties out\ as it starts: the log tells)
# (on IXFS with an extension: the file itself, not a copy RISC OS made)
if grep -q "dragout: 1 from RISC OS" $d/err && grep -q "dragout: .*hd4.FromPC.txt (itself)" $d/err &&
   ! ls winroot/riscos/host/out/*/FromPC* >/dev/null 2>&1; then
	echo "PASS drag out: the Filer's file given for Windows's drag, as itself"
else
	echo "FAIL drag out"; grep dragout $d/err; fail=1
fi
if grep -q "selection box: stays in RISC OS" $d/err; then echo "PASS drag out: a selection box stays in RISC OS"
else echo "FAIL drag out: the selection box"; fail=1; fi
# 3: HardDisc4's own FromPC.txt, a 5 GB file (sparse) and a drag-out copy,
# pasted together into HardDisc4's window
printf 'the original\r\n' > winroot/hd4/FromPC.txt
mkdir -p winroot/riscos/host/out/7
printf 'a drag-out copy\r\n' > winroot/riscos/host/out/7/Copied.txt
rm -f $d/src/Big.bin; fsutil sparse setflag "$(cygpath -w $d/src/Big.bin)" >/dev/null 2>&1
truncate -s 5G $d/src/Big.bin
rm -f winroot/riscos/host/log*
powershell -NoProfile -Command "Set-Clipboard -Path (Resolve-Path winroot/hd4/FromPC.txt),(Resolve-Path $d/src/Big.bin),(Resolve-Path winroot/riscos/host/out/7/Copied.txt)"
cat > $d/ev3 <<'E'
40 key 0x47
41 click 46 735 0x70
44 click 300 440 0x70
45 paste
50 shot pasted-3
52 quit
E
run $d/ev3 60
if grep -a -q "not copied: .*FromPC/txt is in" winroot/riscos/host/log* && [ "$(cat winroot/hd4/FromPC.txt)" = "$(printf 'the original\r\n')" ]; then
	echo "PASS a file pasted into its own folder isn't copied over itself"
else echo "FAIL the file pasted into its own folder"; cat winroot/riscos/host/log*; od -c winroot/hd4/FromPC.txt | head -3; fail=1; fi
if grep -q "Big.bin is 4 GB or more: not given" $d/err && [ ! -e winroot/hd4/Big.bin ] && [ ! -e winroot/hd4/Big/bin ]; then
	echo "PASS a file of 4 GB or more isn't given to RISC OS"
else echo "FAIL the 4 GB file"; grep drop: $d/err; ls winroot/hd4 | grep -i big; fail=1; fi
if grep -q "Copied.txt is RoWin's own drag-out copy: not given" $d/err && [ ! -e winroot/hd4/Copied.txt ]; then
	echo "PASS a drag-out copy isn't given back to RISC OS"
else echo "FAIL the drag-out copy"; grep drop: $d/err; fail=1; fi
rm -f winroot/hd4/FromPC.txt winroot/hd4/Big* winroot/hd4/Copied* $d/src/Big.bin
rm -rf winroot/riscos/host/out/7
exit $fail

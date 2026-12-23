#!/bin/sh
# update-win.sh
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# RoWin's Configure's Updates (engine/win/update.c), on the PC in MSYS2
# MINGW64 from the repo root, with the network: from assets' RISC OS and
# HardDisc4 (HD4=another HardDisc4, such as a copy of the Mac's), adopt,
# check and install the tested releases, then check what's installed and
# that riscos-harddisc's postinst steps were done. SUMS=FILE writes the
# result's SHA-256 list, to compare with tools/runway-update's on the Mac
# (the same starting disc gives the same files).
set -u
export MSYS2_ARG_CONV_EXCL='*'
d=/tmp/update-win
rm -rf $d; mkdir -p $d/riscos $d/opt/riscos $d/updates
cp -r "${HD4:-assets/hd4}" $d/riscos/HardDisc4
cp assets/RISCOS.IMG $d/
cp assets/native/NativeSupport,ffa assets/native/NativeBoot,feb $d/opt/riscos/
cp apps/romac/tested-releases $d/updates/tested
w=$(cygpath -w $d) a=$(cygpath -w "$PWD/assets") u=build-win/runway.exe
fail=0
check() { if eval "$2"; then echo "PASS $1"; else echo "FAIL $1"; fail=1; fi; }
$u --rowin-update "$w" adopt "$a"
check "adopt records the app's versions" "grep -q '^riscos-rom ' $d/updates/installed"
check "Debian's version order" "[ \"\$($u --rowin-update '$w' vcmp 1.0~rc1 1.0)\" = -1 ] && [ \"\$($u --rowin-update '$w' vcmp 1:0.1 2.0)\" = 1 ]"
$u --rowin-update "$w" check > $d/check.out 2>&1
check "check fetches the lists" "grep -q '^Reading package lists... Done' $d/check.out"
$u --rowin-update "$w" install > $d/install.out 2>&1
check "install succeeds" "grep -q ' upgraded, 0 newly installed' $d/install.out && ! grep -q '^[EW]:' $d/install.out"
grep -v '^#' apps/romac/tested-releases | while read -r p v rest; do
	[ -n "$p" ] && { grep -q "^$p $v " $d/updates/installed || echo "  not installed: $p $v"; }
done > $d/missing
check "the tested releases are installed" "[ ! -s $d/missing ]"
tb="$d/riscos/HardDisc4/!Boot/Choices/Boot/TestBed,feb"
check "postinst: TestBed out of PreDesk, every line through X" "[ -f '$tb' ] && grep -q NVMe.Load '$tb' && ! grep -v '^[ \t]*\$' '$tb' | grep -qv '^[ \t]*[|Xx]'"
$u --rowin-update "$w" install > $d/again.out 2>&1
check "a second install has nothing to do" "grep -q '^0 upgraded' $d/again.out"
if [ -n "${SUMS:-}" ]; then
	(cd $d/riscos/HardDisc4 && find . -type f -print0 | LC_ALL=C sort -z | xargs -0 sha256sum
	 cd $d && sha256sum RISCOS.IMG opt/riscos/NativeSupport,ffa opt/riscos/NativeBoot,feb | sed 's|opt/riscos|native|') > "$SUMS"
fi
exit $fail

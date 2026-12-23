#!/bin/sh
# filecore-disc-win.sh
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# A real disc in RISC OS's format (win/filecore.c): a fixed VHD holding the
# Mac's HForm'd Test.hdf, attached (diskpart: needs an administrator's
# shell; Windows sees an uninitialised disc, as a RISC OS stick), is found,
# opened by RoWin's administrator helper (no prompt from an elevated shell)
# and given to SCSILinux as a SCSI:: drive; a file saved there is on the
# disc after. RUNWAY_FILECORE_ANY_DISC=1 lets a virtual disc count.
set -u
export MSYS2_ARG_CONV_EXCL='*'
net session >/dev/null 2>&1 || { echo "SKIP: needs an administrator's shell"; exit 0; }
d=winroot/tmp/fcd
rm -rf $d; mkdir -p $d; cp assets/nv.bin $d/nv.bin
v=$(cygpath -w "$PWD/$d/fc.vhd")
printf 'create vdisk file="%s" maximum=64 type=fixed\n' "$v" > $d/mk.txt
printf 'select vdisk file="%s"\nattach vdisk\n' "$v" > $d/at.txt
printf 'select vdisk file="%s"\ndetach vdisk\n' "$v" > $d/de.txt
diskpart /s "$(cygpath -w $d/mk.txt)" >/dev/null
dd if=assets/FileCore/Test.hdf of=$d/fc.vhd conv=notrunc bs=1M status=none
diskpart /s "$(cygpath -w $d/at.txt)" >/dev/null
cat > $d/b,fd1 <<'BAS'
t%=TIME:dr%=-1
REPEAT
FOR i%=0 TO 7
SYS "XOS_File",17,"SCSI::"+STR$i%+".$" TO k% ;f%
IF (f% AND 1)=0 AND k%=2 THEN dr%=i%
NEXT
UNTIL dr%>=0 OR TIME-t%>2000
PRINT "FC drive ";dr%
IF dr%<0 THEN END
f$="SCSI::"+STR$dr%+".$.OnTheDisc"
o%=OPENOUT(f$):BPUT#o%,"saved on a real disc by RoWin":CLOSE#o%
g%=OPENIN(f$):a$=GET$#g%:CLOSE#g%
PRINT "FC read ";a$
BAS
cat > $d/run,feb <<'OBEY'
RMLoad IXFS:$.opt.riscos.NativeSupport
RMEnsure SharedUnixLibrary 0 RMLoad IXFS:$.hd4.TestBed.Modules.SharedULib
RMLoad IXFS:$.hd4.TestBed.Modules.SCSILinux
BASIC -quit IXFS:$.tmp.fcd.b
OBEY
export RUNWAY_ROOT=$(cygpath -m "$PWD/winroot") RUNWAY_FILECORE_ANY_DISC=1
RISC_OS_Alias_IXFSBoot='Obey IXFS:$.tmp.fcd.run' timeout 90 build-win/runway.exe assets/RISCOS.IMG --nvram /tmp/fcd/nv.bin </dev/null >$d/out 2>$d/err
diskpart /s "$(cygpath -w $d/de.txt)" >/dev/null
o=$(tr -d '\r' < $d/out | grep -a '^FC ')
fail=0
check() { if eval "$2"; then echo "PASS $1"; else echo "FAIL $1"; fail=1; fi; }
check "the disc was found and opened by the helper" "grep -a -q 'is RISC OS.s (FileCore' $d/err"
check "it's a SCSI:: drive" "echo \"\$o\" | grep -q 'FC drive [0-7]'"
check "a file saved there reads back" "echo \"\$o\" | grep -q 'FC read saved on a real disc by RoWin'"
check "and it's on the disc" "grep -a -q 'saved on a real disc by RoWin' $d/fc.vhd"
[ $fail = 0 ] || { echo "$o"; grep -a "media:" $d/err | head; }
rm -f $d/fc.vhd
exit $fail

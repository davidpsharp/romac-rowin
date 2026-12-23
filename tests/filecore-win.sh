#!/bin/sh
# filecore-win.sh
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# FileCore disc images for SCSIFS (win/filecore.c, through RISC OS's
# SCSILinux and the guest's Unix seqpacket socket): assets/FileCore/Test.hdf
# (formatted by HForm on the Mac), copied into RUNWAY_FILECORE_DIR, appears as
# a SCSI:: drive (SCSILinux, as !Boot's TestBed loads it); a file saved there is read back, and is in the image after.
set -u
export MSYS2_ARG_CONV_EXCL='*'
d=winroot/tmp/fc
rm -rf $d; mkdir -p $d/FileCore; cp assets/nv.bin $d/nv.bin
cp assets/FileCore/Test.hdf $d/FileCore/Test.hdf
cat > $d/b,fd1 <<'BAS'
t%=TIME:dr%=-1
REPEAT
FOR i%=0 TO 7
SYS "XOS_File",17,"SCSI::"+STR$i%+".$" TO k% ;f%
IF (f% AND 1)=0 AND k%=2 THEN dr%=i%
NEXT
UNTIL dr%>=0 OR TIME-t%>1500
PRINT "FC drive ";dr%
IF dr%<0 THEN END
f$="SCSI::"+STR$dr%+".$.FromRoWin"
o%=OPENOUT(f$):BPUT#o%,"saved on SCSIFS by RoWin":CLOSE#o%
g%=OPENIN(f$):a$=GET$#g%:CLOSE#g%
PRINT "FC read ";a$
BAS
cat > $d/run,feb <<'OBEY'
RMLoad IXFS:$.opt.riscos.NativeSupport
RMEnsure SharedUnixLibrary 0 RMLoad IXFS:$.hd4.TestBed.Modules.SharedULib
RMLoad IXFS:$.hd4.TestBed.Modules.SCSILinux
BASIC -quit IXFS:$.tmp.fc.b
OBEY
export RUNWAY_ROOT=$(cygpath -m "$PWD/winroot") RUNWAY_FILECORE_DIR=$(cygpath -m "$PWD/$d/FileCore")
RISC_OS_Alias_IXFSBoot='Obey IXFS:$.tmp.fc.run' timeout 90 build-win/runway.exe assets/RISCOS.IMG --nvram /tmp/fc/nv.bin </dev/null >$d/out 2>$d/err
o=$(tr -d '\r' < $d/out | grep -a '^FC ')
fail=0
check() { if eval "$2"; then echo "PASS $1"; else echo "FAIL $1"; fail=1; fi; }
check "the image is a SCSI:: drive" "echo \"\$o\" | grep -q 'FC drive [0-7]'"
check "a file saved there reads back" "echo \"\$o\" | grep -q 'FC read saved on SCSIFS by RoWin'"
check "and it's in the image on Windows" "grep -a -q 'saved on SCSIFS by RoWin' $d/FileCore/Test.hdf"
[ $fail = 0 ] || { echo "$o"; grep -a -i "media\|filecore\|unix\|socket" $d/err | head; }
exit $fail

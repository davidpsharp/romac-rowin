#!/bin/sh
# places-win.sh
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# IXFS:$ as the PC's places (win/syscall.c, as RoMac's mac/root.c): with
# RUNWAY_DATA set (the app), IXFS:$ lists Home, Public (and OneDrive where
# it's set up); a file in the user's folder opens as IXFS:$.Home.NAME; the
# data folder's own paths (IXFS:$.riscos..., /opt/riscos) still work.
set -u
export MSYS2_ARG_CONV_EXCL='*'
d=winroot/tmp/places
rm -rf $d; mkdir -p $d; cp assets/nv.bin $d/nv.bin
home=$(cygpath -u "$USERPROFILE")
printf 'from the home folder\n' > "$home/rowin-places-test.txt"
cat > $d/b,fd1 <<'BAS'
DIM b% 256
n%=0:REPEAT:SYS "OS_GBPB",9,"IXFS:$",b%,1,n%,256,"*" TO ,,,r%,n%
IF r%>0 THEN l$="":i%=0:WHILE b%?i%>31:l$+=CHR$(b%?i%):i%+=1:ENDWHILE:PRINT "PLACES lists ";l$
UNTIL n%=-1
g%=OPENIN("IXFS:$.Home.rowin-places-test/txt")
IF g% THEN PRINT "PLACES open ";GET$#g%:CLOSE#g% ELSE PRINT "PLACES no open"
SYS "XOS_File",17,"IXFS:$.opt.riscos.NativeSupport" TO t%
PRINT "PLACES native ";t%
BAS
cat > $d/run,feb <<'OBEY'
RMLoad IXFS:$.opt.riscos.NativeSupport
BASIC -quit IXFS:$.tmp.places.b
OBEY
export RUNWAY_ROOT=$(cygpath -m "$PWD/winroot") RUNWAY_DATA=$(cygpath -w "$PWD/winroot")
RISC_OS_Alias_IXFSBoot='Obey IXFS:$.tmp.places.run' timeout 60 build-win/runway.exe assets/RISCOS.IMG --nvram /tmp/places/nv.bin </dev/null >$d/out 2>$d/err
rm -f "$home/rowin-places-test.txt"
o=$(tr -d '\r' < $d/out | grep -a PLACES)
fail=0
check() { if eval "$2"; then echo "PASS $1"; else echo "FAIL $1"; fail=1; fi; }
check "IXFS:\$ lists Home and Public" "echo \"\$o\" | grep -q 'lists Home' && echo \"\$o\" | grep -q 'lists Public'"
check "IXFS:\$ doesn't list the data folder (riscos, opt)" "! echo \"\$o\" | grep -q -E 'lists (riscos|opt)\$'"
check "IXFS:\$.Home.rowin-places-test/txt opens" "echo \"\$o\" | grep -q 'open from the home folder'"
check "the data folder's /opt/riscos still works" "echo \"\$o\" | grep -q 'native 1'"
[ $fail = 0 ] || echo "$o"
exit $fail

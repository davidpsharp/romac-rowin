#!/bin/sh
# names-win.sh
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# File names beyond ASCII (win/syscall.c's win_name_in/out, as RoMac's): RISC
# OS saves Price£List (byte &A3) and Windows shows it as Price£List; Windows's
# café.txt opens in RISC OS as caf<&E9>/txt; and RISC OS's listing gives
# that name back in RISC OS's bytes.
set -u
export MSYS2_ARG_CONV_EXCL='*'
d=winroot/tmp/names
rm -rf $d; mkdir -p $d; cp assets/nv.bin $d/nv.bin
printf 'from Windows\n' > "$d/café.txt"
cat > $d/b,fd1 <<'BAS'
f%=OPENOUT("IXFS:$.tmp.names.Price"+CHR$163+"List"):BPUT#f%,"from RISC OS":CLOSE#f%
g%=OPENIN("IXFS:$.tmp.names.caf"+CHR$233+"/txt")
IF g% THEN PRINT "NAMES open ";GET$#g%:CLOSE#g% ELSE PRINT "NAMES no open"
DIM b% 256
n%=0:REPEAT:SYS "OS_GBPB",9,"IXFS:$.tmp.names",b%,1,n%,256,"caf*" TO ,,,r%,n%
IF r%>0 THEN $(b%+20)="":l$="":i%=0:WHILE b%?i%>31:l$+=CHR$(b%?i%):i%+=1:ENDWHILE:PRINT "NAMES listed ";LEN l$;" ";ASC(MID$(l$,4,1))
UNTIL n%=-1
BAS
cat > $d/run,feb <<'OBEY'
RMLoad IXFS:$.opt.riscos.NativeSupport
BASIC -quit IXFS:$.tmp.names.b
OBEY
export RUNWAY_ROOT=$(cygpath -m "$PWD/winroot")
RISC_OS_Alias_IXFSBoot='Obey IXFS:$.tmp.names.run' timeout 60 build-win/runway.exe assets/RISCOS.IMG --nvram /tmp/names/nv.bin </dev/null >$d/out 2>$d/err
fail=0
check() { if eval "$2"; then echo "PASS $1"; else echo "FAIL $1"; fail=1; fi; }
check "RISC OS's Price£List is Price£List in Windows" "[ -f '$d/Price£List' ]"
check "Windows's café.txt opens in RISC OS by its RISC OS name" "tr -d '\r' < $d/out | grep -aq 'NAMES open from Windows'"
check "RISC OS lists it with é as one byte (&E9 = 233)" "tr -d '\r' < $d/out | grep -aq 'NAMES listed 8 233'"
[ $fail = 0 ] || { tr -d '\r' < $d/out | grep -a NAMES; ls $d; }
exit $fail

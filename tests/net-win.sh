#!/bin/sh
# net-win.sh
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# RoWin: the network. RISC OS's Internet module opens a TCP connection to
# 1.1.1.1 port 80 (tests/net/fetch.bas: Socket_Creat, _Connect, _Write,
# _Read), sends an HTTP request and prints the reply's first line. Passes if
# it's an HTTP reply. Needs a network. Run in MSYS2 MINGW64 from the repo root.
d=winroot/tmp/runway-net
rm -rf $d; mkdir -p $d
cp tests/net/fetch.bas $d/fetch,fd1
cp assets/nv.bin $d/nv.bin
printf 'RMLoad IXFS:$.opt.riscos.NativeSupport\nBASIC -quit IXFS:$.tmp.runway-net.fetch\n' > $d/boot,feb
export RUNWAY_ROOT=$(cygpath -m "$PWD/winroot") MSYS2_ARG_CONV_EXCL='*'
export RISC_OS_Alias_IXFSBoot='Obey IXFS:$.tmp.runway-net.boot'
timeout 60 build-win/runway.exe ${ENGINE:+--engine $ENGINE} $NET_OPTS assets/RISCOS.IMG --nvram /tmp/runway-net/nv.bin \
	--abort-on-input </dev/null >$d/out 2>$d/err
st=$?
tr -d '\r' < $d/out | grep -a "^NET"
if tr -d '\r' < $d/out | grep -q -a "^NET OK HTTP/"; then echo "PASS network (exit $st)"; else
	echo "FAIL network (exit $st; logs in $d)"; tail -n 5 $d/err; exit 1; fi

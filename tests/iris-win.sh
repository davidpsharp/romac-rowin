#!/bin/sh
# iris-win.sh
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# RoWin: Iris (the WebKit browser) opens a page over the network, headless:
# the desktop boots (as tests/desktop-win.sh), a start-up task runs Iris with
# URL (default https://example.com/), and the screen is saved every 30 s to
# winroot/tmp/iris. Needs winroot/hd4/Iris (!Iris with ,xxx file types:
# tools/xattr-to-suffix.py makes it from a Mac disc). Look at the last
# shot, or set PAGE to a local file under hd4 instead of URL.
#   tests/iris-win.sh [URL] [SECONDS]
url=${1:-https://example.com/}
secs=${2:-150}
d=winroot/tmp/iris
rm -rf $d; mkdir -p $d; cp assets/nv.bin $d/nv.bin
task='winroot/hd4/!Boot/Choices/Boot/Tasks/ZZIris,feb'
# a local page that sends Iris to URL (its --url takes a URI file, not a URL)
printf '<html><head><meta http-equiv="refresh" content="0;url=%s"></head><body>Going to %s</body></html>\n' "$url" "$url" \
	> 'winroot/hd4/Iris/goto,faf'
printf 'Run IXFS:$.hd4.Iris.!Iris.!Run --html IXFS:$.hd4.Iris.goto\n' > "$task"
: > $d/events; i=30
while [ $i -le $secs ]; do echo "$i shot s$(printf %04d $i)" >> $d/events; i=$((i + 30)); done
echo "$((secs + 1)) quit" >> $d/events
export RUNWAY_ROOT=$(cygpath -m "$PWD/winroot") MSYS2_ARG_CONV_EXCL='*'
export RISC_OS_IXFS_HardDisc4='IXFS:$.hd4' RISC_OS_Alias_IXFSBoot='Obey IXFS:$.opt.riscos.NativeBoot'
export RUNWAY_HEADLESS=$(cygpath -m "$PWD/$d") RUNWAY_HEADLESS_SCRIPT=$d/events RUNWAY_HEADLESS_INTERVAL=0
export RUNWAY_HEADLESS_SECS=$((secs + 5)) RUNWAY_SOUND_SILENT=1
timeout $((secs + 60)) build-win/runway.exe assets/RISCOS.IMG --highmem --nvram /tmp/iris/nv.bin </dev/null >$d/out 2>$d/err
st=$?
rm -f "$task" winroot/hd4/Iris/goto,faf
echo "exit $st, $(ls $d/s*.ppm 2>/dev/null | wc -l) shots in $d"
grep -a -i "unsupported\|not built\|ENOSYS" $d/err | sort | uniq -c | head

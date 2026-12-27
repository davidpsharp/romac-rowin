#!/bin/sh
# here-mac.sh
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# Alt+Menu on a Filer window: the !RoMac task's menu for the window's
# folder (Show in Finder, Copy Mac path, Open Terminal here, Open RiSH here).
# Runs RoMac on a clone of the data folder with the repo's hd4-overlay (the
# task under test), driven by EVENTS (a RUNWAY_EVENTS file; default: boot and
# a screenshot at 25 s). Prints the run's directory: out (the log),
# shots/*.ppm, data/hd4 (the disc, with IXFS:$.riscos.host's log in
# data/host/log).
#
#   EVENTS=FILE [HERE_OPEN=1] tests/here-mac.sh [BIN]      (default build-mac/runway)
set -e
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/.." && pwd)
bin=${1:-$PWD/build-mac/runway}
data=${DATA:-$HOME/Library/RoMac}
app=${APP:-/Applications/RoMac.app/Contents/Resources}
[ -x "$bin" ] || { echo "here-mac: no $bin" >&2; exit 2; }
d=$(mktemp -d /tmp/rwhere-XXXXXX)
d=$(cd "$d" && pwd -P)
cp -cR "$data" "$d/data"
mkdir -p "$d/shots" "$d/res"
# the app's resources, but the repo's overlay (the task under test)
for f in "$app"/*; do
	[ "$(basename "$f")" = hd4-overlay ] || ln -s "$f" "$d/res/$(basename "$f")"
done
ln -s "$repo/apps/romac/hd4-overlay" "$d/res/hd4-overlay"
if [ -n "$EVENTS" ]; then cp "$EVENTS" "$d/events"; else printf '25 shot boot\n27 quit\n' >"$d/events"; fi
# Finder and Terminal: only logged, unless HERE_OPEN is set
[ -n "$HERE_OPEN" ] || export RUNWAY_HERE_LOG_ONLY=1
# the task's log, from RoMac's shared folder (deleted when RoMac quits)
( while sleep 1; do for l in "${TMPDIR:-/tmp}"/RoMac-*/riscos/host/log*; do
	[ -f "$l" ] && [ "$l" -nt "$d/events" ] && cp "$l" "$d/task-log"; done; done ) &
copier=$!
ROMAC_RESOURCES="$d/res" ROMAC_DATA="$d/data" ROMAC_BIN="$bin" RUNWAY_DISPLAY=builtin ROMAC_DISPLAY=builtin \
RUNWAY_HIRES=0 RUNWAY_EVENTS="$d/events" RUNWAY_SHOTDIR="$d/shots" RUNWAY_PASTEBOARD=romac-here-test \
	timeout 200 "$d/res/romac" >"$d/out" 2>&1 </dev/null || true
kill $copier 2>/dev/null || true
echo "$d"

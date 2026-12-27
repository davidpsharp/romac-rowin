#!/bin/sh
# make-stricthw.sh
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# Assembles apps/romac/stricthw/stricthw.s into the StrictHW module (OUT,
# a RISC OS module file, ,ffa), or another source given, as ShareNote's.
# Needs clang and LLVM's objcopy.
#   tools/make-stricthw.sh OUT [SOURCE.s]
set -e
here=$(cd "$(dirname "$0")/.." && pwd)
oc=$(command -v llvm-objcopy || echo /opt/homebrew/opt/llvm/bin/llvm-objcopy)
t=$(mktemp -d)
clang -target armv7a-none-eabi -c "${2:-$here/apps/romac/stricthw/stricthw.s}" -o "$t/p.o"
"$oc" -O binary --only-section=.text "$t/p.o" "$1"
rm -r "$t"

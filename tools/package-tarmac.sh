#!/bin/sh
# package-tarmac.sh
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# Package Tarmac as a stripped binary that Runway can build against without
# Tarmac's source (cmake -DTARMAC_PREBUILT=DIR).
#
#   tools/package-tarmac.sh [TARMAC_SOURCE] [OUT_DIR]
#
# Defaults: third_party/tarmac, prebuilt/tarmac-<os>-<arch> (kept in git, so
# Runway builds without Tarmac's source; commit it after packaging). Run on each platform
# you ship for (macOS arm64, Linux arm64, ...); the result holds:
#   include/tarmac.h   the C API (the only interface Runway uses)
#   lib/libtarmac.a    one object: only the tarmac_* functions are global; the
#                      rest are made local, then their names and the debug
#                      information are stripped
#   LICENSE            Tarmac's licence, which goes with the binary
#   BUILD-INFO         Tarmac's version, branch and commit (with Tarmac's
#                      site, TARMAC_URL), for matching bug reports
set -e
src=$(cd "${1:-third_party/tarmac}" && pwd)
os=$(uname -s | tr A-Z a-z)
case $os in mingw*|msys*) os=windows ;; esac	# MSYS2 (MINGW64_NT-10.0-...): CMake's name
arch=$(uname -m)
out=${2:-prebuilt/tarmac-$os-$arch}
url=${TARMAC_URL:-https://davidsharp.com/tarmac}
# the processors built in: only the Cortex-A72 (RISC OS on Linux's), as
# Runway uses no other; TARMAC_EMULATED_SUPPORT=all for every one
emu=${TARMAC_EMULATED_SUPPORT:-a72}
work=$(mktemp -d /tmp/tarmac-pkg-XXXXXX)
trap 'rm -rf "$work"' EXIT

cmake -S "$src" -B "$work/build" -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_FLAGS=-fno-rtti \
	-DTARMAC_BUILD_TESTS=OFF -DTARMAC_BUILD_BENCH=OFF -DTARMAC_EMULATED_SUPPORT="$emu" >/dev/null
cmake --build "$work/build" --target tarmac -j >/dev/null
lib=$(find "$work/build" -name libtarmac.a | head -1)

# the public functions: those the header names that the library defines
grep -oE '\btarmac_[a-z0-9_]+ *\(' "$src/include/tarmac.h" | sed 's/ *(//' | sort -u >"$work/named"
nm -g "$lib" 2>/dev/null | awk '$2 ~ /^[TDBS]$/ {print $3}' | sed 's/^_//' | sort -u >"$work/defined"
comm -12 "$work/named" "$work/defined" >"$work/api"

mkdir "$work/o"
(cd "$work/o" && ar x "$lib")
if [ "$os" = windows ]; then
	# PE objects (.obj from MinGW-w64), joined into one. Merging them into
	# one section of each kind, as for ELF, passes PE's 65,535 relocations
	# a section; and PE's ld -r keeps each object's references to another's
	# symbols as references, so those can't be made local. Instead every
	# name Tarmac defines but the API's becomes a meaningless one (__tm_N),
	# references and all, and the debug information is stripped
	ld -r -o "$work/tarmac.o" "$work"/o/*.obj
	strip --strip-debug "$work/tarmac.o"
	nm --defined-only "$work/tarmac.o" | awk -v api="$work/api" '
		BEGIN { while ((getline n < api) > 0) keep[n] = 1 }
		NF == 3 && !($3 in keep) && $3 !~ /^\./ && !($3 in seen) { seen[$3] = 1; print $3, "__tm_" ++i }' >"$work/rename"
	# and the pointers to them (.refptr.NAME)
	nm "$work/tarmac.o" | awk -v r="$work/rename" '
		BEGIN { while ((getline l < r) > 0) { split(l, f, " "); to[f[1]] = f[2] } }
		{ n = $NF } n ~ /^\.refptr\./ && !(n in seen) { seen[n] = 1; b = substr(n, 9); if (b in to) print n, ".refptr." to[b] }' >>"$work/rename"
	objcopy --redefine-syms="$work/rename" "$work/tarmac.o"
	# COMDAT sections, and their section symbols, are named after their
	# function (".text$_ZN..."): meaningless names instead (".text$s1"),
	# in batches to keep within Windows's command-line length
	objdump -h "$work/tarmac.o" | awk '$1 ~ /^[0-9]+$/ && $2 ~ /\$.*_Z/ && !($2 in seen) { seen[$2] = 1; b = $2; sub(/\$.*/, "", b); print $2, b "$s" ++i }' >"$work/sections"
	awk '{ print "--rename-section", $1 "=" $2 }' "$work/sections" | split -l 100 - "$work/sect."
	for f in "$work"/sect.*; do
		# shellcheck disable=SC2046
		objcopy $(cat "$f") "$work/tarmac.o"
	done
	objcopy --redefine-syms="$work/sections" "$work/tarmac.o"
elif [ "$os" = darwin ]; then
	sed 's/^/_/' "$work/api" >"$work/syms"
	ld -r -arch "$arch" -exported_symbols_list "$work/syms" -o "$work/tarmac.o" "$work"/o/*.o
	strip -S -x "$work/tarmac.o"
else
	# one section of each kind, not one per template function named after
	# it, and no COMDAT groups (the object is the whole library)
	cat >"$work/merge.ld" <<'LD'
SECTIONS {
	.text : { *(.text .text.*) }
	.rodata : { *(.rodata .rodata.*) }
	.data.rel.ro : { *(.data.rel.ro .data.rel.ro.*) }
	.data : { *(.data .data.*) }
	.bss : { *(.bss .bss.*) }
	.gcc_except_table : { *(.gcc_except_table .gcc_except_table.*) }
}
LD
	ld -r --force-group-allocation -T "$work/merge.ld" -o "$work/tarmac.o" "$work"/o/*.o
	objcopy --keep-global-symbols="$work/api" "$work/tarmac.o"
	strip --strip-debug --discard-all "$work/tarmac.o"
	objcopy --strip-unneeded "$work/tarmac.o"
	# names strip has to keep (template code in COMDAT sections, which
	# relocations refer to by symbol, and C++'s "unique" statics) become
	# meaningless ones: nothing outside Tarmac refers to them
	nm --defined-only "$work/tarmac.o" | awk -v api="$work/api" '
		BEGIN { while ((getline n < api) > 0) keep[n] = 1 }
		NF == 3 && !($3 in keep) && $3 !~ /^\./ && !($3 in seen) { seen[$3] = 1; print $3, "t" ++i }' >"$work/rename"
	objcopy --redefine-syms="$work/rename" "$work/tarmac.o"
fi

rm -rf "$out"
mkdir -p "$out/include" "$out/lib"
cp "$src/include/tarmac.h" "$out/include/"
ar rcs "$out/lib/libtarmac.a" "$work/tarmac.o"
cp "$src/LICENSE" "$out/LICENSE"
{
	# the version in Tarmac's source, then git's description from its tags
	# (v0.3.0-57-g7faf105: 57 commits after the v0.3.0 tag)
	echo "Tarmac $(grep -m1 'project(tarmac VERSION' "$src/CMakeLists.txt" | sed 's/.*VERSION \([0-9.]*\).*/\1/')"
	# (TARMAC_DESCRIBE, TARMAC_BRANCH and TARMAC_COMMIT for a source copied
	# without git, as to a PC)
	echo "describe ${TARMAC_DESCRIBE:-$(git -C "$src" describe --tags --long --abbrev=7 HEAD 2>/dev/null || echo none)}"
	c=${TARMAC_COMMIT:-$(git -C "$src" rev-parse HEAD 2>/dev/null || echo unknown)}
	[ -z "$TARMAC_COMMIT" ] && [ -n "$(git -C "$src" status --porcelain --untracked-files=no 2>/dev/null)" ] && c="$c (with uncommitted changes)"
	echo "branch ${TARMAC_BRANCH:-$(git -C "$src" rev-parse --abbrev-ref HEAD 2>/dev/null || echo unknown)}"
	echo "commit $c"
	echo "source $url"
	echo "processors $emu"
	echo "built $(date -u '+%Y-%m-%d %H:%M UTC') on $os $arch"
} >"$out/BUILD-INFO"
echo "$out: $(wc -c <"$out/lib/libtarmac.a" | tr -d ' ') bytes; global symbols:"
nm -g "$out/lib/libtarmac.a" | awk '$2 ~ /^[TDBS]$/' | wc -l

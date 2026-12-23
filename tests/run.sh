#!/bin/sh
# run.sh
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# Runway's tests. Run in rol-clean from the repo root, after building.
set -e
mkdir -p build/tests
arm-linux-gnueabihf-gcc -O2 -marm -march=armv7-a+fp -mfloat-abi=hard -ffreestanding -fno-builtin -nostdlib -static \
	-o build/tests/hello tests/hello.c
expect="hello from ARM, argc 2, argv[1] world
machine armv8l
file size 3
mmap 3 munmap 0
clock 1
tls 1 kuser version 5
counter 100000
sigusr1 10 code -6
sigsegv addr 16 write 1
timer signal 40 value 7 sigsuspend -4
seccomp 0 sigsys result 67 call_addr ok 1 syscall 291"
fail=0
for engine in native threaded interpreter; do
	for swi in "" --no-fast-swi; do
		build/runway --engine $engine $swi build/tests/hello world >build/tests/out 2>&1 && st=0 || st=$?
		out=$(grep -v "^Runway: timer_create" build/tests/out)
		if [ "$out" = "$expect" ] && [ $st = 3 ]; then
			echo "PASS hello ($engine $swi)"
		else
			echo "FAIL hello ($engine $swi, exit $st):"; echo "$out"; fail=1
		fi
	done
done

# R2: boot RISCOS.IMG headless and run a BASIC one-liner from a boot-alias Obey file
if [ -f assets/RISCOS.IMG ]; then
	d=/tmp/runway-boot
	mkdir -p $d
	printf '10 PRINT 6*7\n' > $d/sum,fd1
	printf 'BASIC -quit IXFS:$.tmp.runway-boot.sum\n' > $d/boot,feb
	cp assets/nv.bin $d/nv.bin
	for engine in native interpreter; do
		RISC_OS_Alias_IXFSBoot='Obey IXFS:$.tmp.runway-boot.boot' timeout 120 \
			build/runway --engine $engine assets/RISCOS.IMG --nvram $d/nv.bin --abort-on-input \
			</dev/null >$d/out 2>$d/err && st=0 || st=$?
		if [ $st = 117 ] && grep -aq '^ *42$' $d/out && tail -c 3 $d/out | grep -q '\*'; then
			echo "PASS boot to * and PRINT 6*7 ($engine)"
		else
			echo "FAIL boot ($engine, exit $st):"; tail -c 600 $d/out; tail -5 $d/err; fail=1
		fi
	done
fi
exit $fail

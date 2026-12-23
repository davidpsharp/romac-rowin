@ maps-read.s
@ Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
@ Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
@
@ tests/maps-mac.sh: open /proc/self/maps, read it in 100-byte pieces from it
@ and a dup of it in turn, writing it out; exit(0) at end of file.
	.syntax unified
	.arm
	.text
	.globl _start
_start:
	@ mmap2(0, 400 pages, RW, MAP_PRIVATE|MAP_ANON) then every other page read-only
	mov r0, #0
	ldr r1, =0x190000
	mov r2, #3
	mov r3, #0x22
	mvn r4, #0
	mov r5, #0
	mov r7, #192
	svc #0
	mov r6, r0
	mov r5, #200
3:	mov r0, r6
	mov r1, #4096
	mov r2, #1
	mov r7, #125
	svc #0
	add r6, r6, #8192
	subs r5, r5, #1
	bne 3b
	@ open("/proc/self/maps", O_RDONLY)
	adr r0, path
	mov r1, #0
	mov r7, #5
	svc #0
	mov r8, r0            @ fd
	@ dup(fd) -> r9; read alternately from both in 100-byte chunks
	mov r7, #41
	svc #0
	mov r9, r0
	mov r10, #0           @ toggle
1:	tst r10, #1
	moveq r0, r8
	movne r0, r9
	add r10, r10, #1
	adr r1, buf
	mov r2, #100
	mov r7, #3
	svc #0
	cmp r0, #0
	ble 2f
	mov r2, r0
	mov r0, #1
	adr r1, buf
	mov r7, #4
	svc #0
	b 1b
2:	mov r4, r0            @ last read result
	mov r0, r8
	mov r7, #6
	svc #0
	mov r0, r9
	mov r7, #6
	svc #0
	@ a second open, closed after one read: the job must be freed
	adr r0, path
	mov r1, #0
	mov r7, #5
	svc #0
	mov r8, r0
	adr r1, buf
	mov r2, #10
	mov r7, #3
	svc #0
	mov r0, r8
	mov r7, #6
	svc #0
	rsb r0, r4, #0        @ exit(-last) : 0 when it ended at EOF
	mov r7, #1
	svc #0
path:	.asciz "/proc/self/maps"
	.align 2
buf:	.space 128
	.ltorg

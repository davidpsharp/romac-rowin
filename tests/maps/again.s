@ again.s
@ Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
@ Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
@
@ A shared file, then private memory, mapped, taken away and mapped again
@ at the same address, three times each, as RISC OS on Linux does for a dynamic area with a file:
@ anonymous PROT_NONE, then the memory over it, then munmap in 64 KB pieces
@ (less than the megabyte Runway's tables go by). Every page is read and
@ written each time. In RoMac 0.2.2 the second time gave a data
@ abort. Exits 0, or by a signal.
	.syntax unified
	.arm
	.text
	.global _start
	.equ	LEN, 0x2400000
_start:
	mov	r10, #6			@ three times the file, three times private memory
	adr	r0, name
	mov	r1, #0
	ldr	r7, =385		@ memfd_create
	svc	0
	mov	r8, r0
	ldr	r1, =LEN
	mov	r7, #93			@ ftruncate
	svc	0
	cmp	r0, #0
	bne	bad
loop:
	ldr	r0, =0x94000000
	ldr	r1, =LEN
	mov	r2, #0
	mov	r3, #0x32		@ private, fixed, anonymous
	mvn	r4, #0
	mov	r5, #0
	mov	r7, #192		@ mmap2
	svc	0
	ldr	r0, =0x94000000
	ldr	r1, =LEN
	mov	r2, #7
	mov	r3, #0x11		@ shared, fixed
	mov	r4, r8
	cmp	r10, #3
	movle	r3, #0x32		@ (the last three)
	mvnle	r4, #0
	mov	r5, #0
	mov	r7, #192
	svc	0
	ldr	r9, =0x94000000
	cmp	r0, r9
	bne	bad
	ldr	r1, =LEN
	add	r1, r1, r9
1:	ldr	r2, [r0]
	str	r2, [r0]
	add	r0, r0, #4096
	cmp	r0, r1
	blo	1b
	ldr	r6, =LEN
	add	r6, r6, r9
2:	mov	r0, r9			@ munmap, 64 KB at a time
	mov	r1, #0x10000
	mov	r7, #91
	svc	0
	add	r9, r9, #0x10000
	cmp	r9, r6
	blo	2b
	subs	r10, r10, #1
	bne	loop
	mov	r0, #0
	b	out
bad:	mov	r0, #2
out:	mov	r7, #1
	svc	0
name:	.asciz	"again"
	.align
	.ltorg

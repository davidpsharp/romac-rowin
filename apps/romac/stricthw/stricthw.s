@ stricthw.s
@ Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
@ Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
@
@ StrictHW: RoMac's and RoWin's strict hardware mode, the RISC OS side.
@ Tells Runway, through a private Linux call (IXSupport_LinuxSyscall, number
@ RW_STRICTHW), which dynamic areas RISC OS's own access privileges make
@ not executable in User mode (OS_Memory 17's MemPermission_UserX clear), so
@ that running code there faults as on a Pi. RISC OS on Linux maps every area
@ read, write and execute, so Linux's mapping calls don't say. Runway forgets
@ a range when it's unmapped (the area removed). Built by tools/make-stricthw.sh.
@ (No BL: clang leaves those as relocations without a linker; ADR lr and B
@ assemble to plain PC-relative code.)

	.syntax unified
	.arm
	.text
	.equ	RW_STRICTHW, 0x0f07f0	@ ARM private range, unused by Linux
	.equ	XIXSupport_LinuxSyscall, 0x79EC0
	.equ	XOS_DynamicArea, 0x20066
	.equ	XOS_Memory, 0x20068
	.equ	Service_DynamicAreaCreate, 0x90

base:
	.word	0			@ start
	.word	init - base
	.word	0			@ finalisation
	.word	service - base
	.word	title - base
	.word	help - base
	.word	0			@ commands
	.word	0, 0, 0, 0		@ SWIs
	.word	0			@ messages
	.word	flags - base
flags:	.word	1			@ 32-bit compatible

@ lsys: Runway's call r0 (what), r1, r2; returns r0. Keeps r1-r12.
lsys:
	push	{r1-r7, lr}
	ldr	r7, =RW_STRICTHW
	mov	r3, #0
	mov	r4, #0
	mov	r5, #0
	swi	XIXSupport_LinuxSyscall
	mvnvs	r0, #0
	pop	{r1-r7, pc}

@ report: area r2. If User mode can't execute there, tell Runway its range
@ (base to base + maximum size). Keeps r0-r12.
report:
	push	{r0-r6, lr}
	mov	r0, #2
	mov	r1, r2
	swi	XOS_DynamicArea		@ out: r3 base, r4 flags, r5 maximum size
	bvs	9f
	mov	r6, r3
	mov	r3, r5
	and	r1, r4, #15		@ DynAreaFlags_APBits
	mov	r0, #17
	swi	XOS_Memory		@ out: r2 permissions
	bvs	9f
	tst	r2, #1			@ MemPermission_UserX
	bne	9f
	mov	r0, #1			@ Runway: not executable
	mov	r1, r6
	mov	r2, r3
	adr	lr, 71f
	b	lsys
71:
9:	pop	{r0-r6, pc}

init:
	push	{r0-r6, lr}
	mov	r0, #0
	adr	lr, 72f
	b	lsys
72:			@ is Runway's strict hardware mode on?
	ldr	r1, =0x52575053		@ "SPWR"
	cmp	r0, r1
	bne	8f
	mvn	r6, #0			@ the areas there already
1:	mov	r0, #3
	mov	r1, r6
	swi	XOS_DynamicArea
	bvs	2f
	cmn	r1, #1
	beq	2f
	mov	r6, r1
	mov	r2, r1
	adr	lr, 73f
	b	report
73:
	b	1b
2:	cmp	r0, r0			@ V clear
	pop	{r0-r6, pc}
8:	adr	r0, notstrict
	str	r0, [sp]		@ returned as r0
	mov	r1, #0x80000000
	cmp	r1, #1			@ V set: refused
	pop	{r0-r6, pc}

service:
	teq	r1, #Service_DynamicAreaCreate
	movne	pc, lr
	b	report			@ r2 the area

notstrict:
	.word	0
	.asciz	"StrictHW needs RoMac or RoWin with strict hardware mode on"
	.align	2
title:	.asciz	"StrictHW"
help:	.asciz	"StrictHW\t0.02 (11 Dec 2026) RoMac and RoWin strict hardware mode"
	.align	2
	.ltorg

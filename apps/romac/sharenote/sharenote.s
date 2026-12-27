@ sharenote.s
@ Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
@ Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
@
@ ShareNote: says why there are no shared discs in a second RoMac or RoWin.
@ The first has ShareFS's network ports, so in a later one ShareFS runs as
@ if the network were unplugged (engine/sharefs.h). There, a click on the
@ Discs icon and *Share (the Filer's Share too) give an error saying so.
@ The module asks Runway as it starts, through a private Linux call
@ (IXSupport_LinuxSyscall, number RW_SHAREFS); where ShareFS works, or
@ under RISC OS on Linux, it claims nothing. Built by tools/make-stricthw.sh.
@ (No BL: clang leaves those as relocations without a linker.)

	.syntax unified
	.arm
	.text
	.equ	RW_SHAREFS, 0x0f07f1	@ ARM private range, unused by Linux
	.equ	XIXSupport_LinuxSyscall, 0x79EC0
	.equ	XOS_Claim, 0x2001F
	.equ	XOS_Release, 0x20020
	.equ	XFilter_RegisterPostFilter, 0x62641
	.equ	XFilter_DeRegisterPostFilter, 0x62643
	.equ	XTaskManager_TaskNameFromHandle, 0x62680
	.equ	XWimp_ReportError, 0x600DF
	.equ	CLIV, 5
	.equ	Mouse_Click, 6

base:
	.word	0			@ start
	.word	init - base
	.word	final - base
	.word	0			@ service
	.word	title - base
	.word	help - base
	.word	0			@ commands
	.word	0, 0, 0, 0		@ SWIs
	.word	0			@ messages
	.word	flags - base
flags:	.word	1			@ 32-bit compatible
active:	.word	0			@ 1: the vector and filter are claimed

@ lsys: Runway's call r0 (what), r1, r2; returns r0. Keeps r1-r12.
lsys:
	push	{r1-r7, lr}
	ldr	r7, =RW_SHAREFS
	mov	r3, #0
	mov	r4, #0
	mov	r5, #0
	swi	XIXSupport_LinuxSyscall
	mvnvs	r0, #0
	pop	{r1-r7, pc}

init:
	push	{r0-r6, lr}
	mov	r0, #0			@ does ShareFS work here?
	adr	lr, 71f
	b	lsys
71:	cmp	r0, #1			@ 1: no, another has its ports
	bne	9f
	mov	r0, #1			@ its error, and the app's name
	adr	r1, error
	mov	r2, #252
	adr	lr, 72f
	b	lsys
72:	mov	r0, #2
	adr	r1, app
	mov	r2, #16
	adr	lr, 73f
	b	lsys
73:	mov	r0, #CLIV
	adr	r1, cli
	mov	r2, #0
	swi	XOS_Claim
	bvs	9f
	adr	r0, title
	adr	r1, filter
	mov	r2, #0
	mov	r3, #0			@ every task's
	ldr	r4, =~(1 << Mouse_Click)	@ mouse clicks only
	swi	XFilter_RegisterPostFilter
	mov	r0, #1
	str	r0, active
9:	cmp	r0, r0			@ V clear
	pop	{r0-r6, pc}

final:
	push	{r0-r6, lr}
	ldr	r0, active
	cmp	r0, #1
	bne	9f
	mov	r0, #CLIV
	adr	r1, cli
	mov	r2, #0
	swi	XOS_Release
	adr	r0, title
	adr	r1, filter
	mov	r2, #0
	mov	r3, #0
	ldr	r4, =~(1 << Mouse_Click)
	swi	XFilter_DeRegisterPostFilter
9:	cmp	r0, r0
	pop	{r0-r6, pc}

@ same: is the word at r1 (any case; ended by a space or control character)
@ the one at r2 (lower case, ended by 0)? EQ if so. Uses r1-r4.
same:
1:	ldrb	r3, [r1], #1
	ldrb	r4, [r2], #1
	cmp	r4, #0
	beq	2f
	orr	r3, r3, #0x20
	cmp	r3, r4
	beq	1b
	mov	pc, lr
2:	cmp	r3, #0x20
	bhi	3f
	cmp	r3, r3
3:	mov	pc, lr

@ OS_CLI's vector: r0 the command
cli:
	push	{r0-r4, lr}
	mov	r1, r0
1:	ldrb	r3, [r1], #1		@ (leading spaces and stars)
	cmp	r3, #0x20
	cmpne	r3, #0x2A
	beq	1b
	sub	r1, r1, #1
	push	{r1}
	adr	r2, share
	adr	lr, 71f
	b	same
71:	pop	{r1}
	beq	5f
	adr	r2, logon
	adr	lr, 72f
	b	same
72:	beq	5f
	pop	{r0-r4, pc}		@ not ours: passed on
5:	pop	{r0-r4, lr}
	adr	r0, error
	pop	{lr}			@ claimed: to OS_CLI's caller, V set
	push	{r1}
	mov	r1, #0x80000000
	cmp	r1, #1
	pop	{r1}
	mov	pc, lr

@ a task is about to be given a mouse click: r1 the block, r2 the task.
@ Select or Adjust on the icon bar (window -2) icon of ShareFS's filer
filter:
	push	{r0-r7, lr}
	ldr	r3, [r1, #12]
	cmn	r3, #2
	bne	9f
	ldr	r3, [r1, #8]
	tst	r3, #5
	beq	9f
	mov	r0, r2
	swi	XTaskManager_TaskNameFromHandle
	bvs	9f
	mov	r1, r0
	adr	r2, filer
1:	ldrb	r3, [r1], #1		@ (names have spaces: compared whole)
	ldrb	r4, [r2], #1
	cmp	r4, #0
	beq	2f
	cmp	r3, r4
	beq	1b
	b	9f
2:	cmp	r3, #0x20
	bhs	9f
	adr	r0, error
	ldr	r1, =0x301		@ OK; a new-style box, for information
	adr	r2, app
	adr	r3, sprite
	mov	r4, #1
	mov	r5, #0
	swi	XWimp_ReportError
	pop	{r0-r7, lr}
	mvn	r0, #0			@ claimed: the filer doesn't see it
	mov	pc, lr
9:	pop	{r0-r7, pc}

	.ltorg
share:	.asciz	"share"
logon:	.asciz	"sharefslogon"
sprite:	.asciz	"access"
filer:	.asciz	"ShareFS"
	.align	2
title:	.asciz	"ShareNote"
help:	.asciz	"ShareNote\t0.01 (26 Dec 2026) RoMac and RoWin: why ShareFS has no discs"
	.align	2
app:	.space	16
error:	.space	252

@ two-tasks.s
@ Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
@ Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
@
@ Two tasks' files mapped in turn over the same addresses, as RISC OS on
@ Linux maps each task's memfd over the application slot at a task switch
@ (emptying it first with anonymous PROT_NONE). Runway keeps translated code
@ for a page when the same file page comes back unchanged, and keeps it too
@ under pages past the end of a smaller file mapped meanwhile (they can't be
@ entered); this checks that what runs is always the current file's code:
@   bit 1  B (one page) mapped over A: B's code runs at the start
@   bit 2  A mapped again: A's code at the start
@   bit 4  A's code on page 8, which B's file didn't reach
@   bit 8  B mapped again and grown by ftruncate (not written) to reach
@          pages 8 and 9, its code put on page 9 by pwrite64: from page 8,
@          B's zeros (no-ops) run into its code, not A's code kept there
@ Note: Tarmac keys translated code on the host address it came from, and a
@ page's table entry can be either of the guest's two host views (Runway's
@ entry_for), so today this passes on macOS and Windows even without the
@ invalidations; it stays as a check of the behaviour, whichever way the
@ code is found.
@ At 0x40000000 (16 KB aligned: on macOS the block maps the files
@ themselves) and at 0x40101000 (not: indirect pages, through the files'
@ windows). Prints PASS or FAIL with the failed bits of each case (hex);
@ exit 0 or 1.
	.syntax unified
	.arm
	.text
	.globl _start
_start:
	adr	r0, namea
	mov	r1, #0
	ldr	r7, =385		@ memfd_create
	svc	#0
	mov	r8, r0			@ r8: task A's file
	mov	r1, #0x10000
	mov	r7, #93			@ ftruncate
	svc	#0
	adr	r0, nameb
	mov	r1, #0
	ldr	r7, =385
	svc	#0
	mov	r6, r0			@ r6: task B's file
	mov	r9, #0x40000000
	mov	lr, pc		@ (BL would need a linker: tests/maps/mkelf.py has none)
	b	onecase
	mov	r10, r0
	ldr	r9, =0x40101000
	mov	lr, pc
	b	onecase
	orr	r10, r10, r0, lsl #4
	cmp	r10, #0
	bne	failed
	mov	r0, #1
	adr	r1, pass
	mov	r2, #16
	mov	r7, #4			@ write
	svc	#0
	mov	r0, #0
	b	quit
failed:
	adr	r1, fail
	adr	r2, hexd
	and	r0, r10, #15
	ldrb	r0, [r2, r0]
	strb	r0, [r1, #17]
	mov	r0, r10, lsr #4
	ldrb	r0, [r2, r0]
	strb	r0, [r1, #19]
	mov	r0, #1
	mov	r2, #21
	mov	r7, #4
	svc	#0
	mov	r0, #1
quit:
	ldr	r7, =248		@ exit_group
	svc	#0

onecase:
	push	{r4-r7, r11, lr}
	mov	r11, #0
	mov	r0, r6			@ B: one page again
	mov	r1, #0x1000
	mov	r7, #93
	svc	#0
	mov	r0, r8
	adr	r1, code1
	mov	r2, #0
	mov	lr, pc
	b	put
	mov	r0, r8
	adr	r1, code3
	mov	r2, #0x8000
	mov	lr, pc
	b	put
	mov	r0, r6
	adr	r1, code2
	mov	r2, #0
	mov	lr, pc
	b	put
	@ A's turn: both routines translated
	mov	r0, r8
	mov	lr, pc
	b	mapfile
	mov	r1, r9
	mov	lr, pc
	b	hot
	add	r1, r9, #0x8000
	mov	lr, pc
	b	hot
	@ B's turn
	mov	lr, pc
	b	empty
	mov	r0, r6
	mov	lr, pc
	b	mapfile
	blx	r9
	cmp	r0, #2
	orrne	r11, r11, #1
	mov	r1, r9
	mov	lr, pc
	b	hot
	@ A's turn again
	mov	lr, pc
	b	empty
	mov	r0, r8
	mov	lr, pc
	b	mapfile
	blx	r9
	cmp	r0, #1
	orrne	r11, r11, #2
	add	r0, r9, #0x8000
	blx	r0
	cmp	r0, #3
	orrne	r11, r11, #4
	add	r1, r9, #0x8000
	mov	lr, pc
	b	hot
	@ B's turn again; B grows over pages 8 and 9 without writing them
	mov	lr, pc
	b	empty
	mov	r0, r6
	mov	lr, pc
	b	mapfile
	mov	r0, r6
	mov	r1, #0xA000
	mov	r7, #93
	svc	#0
	mov	r0, r6
	adr	r1, code4
	mov	r2, #0x9000
	mov	lr, pc
	b	put
	add	r0, r9, #0x8000
	blx	r0
	cmp	r0, #4
	orrne	r11, r11, #8
	mov	r0, r9
	mov	r1, #0x10000
	mov	r7, #91			@ munmap
	svc	#0
	mov	r0, r11
	pop	{r4-r7, r11, pc}

put:					@ pwrite64(r0, r1, 12, offset r2)
	push	{r4, r5, r7, lr}
	mov	r4, r2
	mov	r2, #12
	mov	r3, #0
	mov	r5, #0
	mov	r7, #181
	svc	#0
	pop	{r4, r5, r7, pc}

mapfile:				@ file r0 at r9, 64 KB, shared, read/write/execute
	push	{r4, r5, r7, lr}
	mov	r4, r0
	mov	r0, r9
	mov	r1, #0x10000
	mov	r2, #7
	mov	r3, #0x11		@ MAP_SHARED | MAP_FIXED
	mov	r5, #0
	mov	r7, #192		@ mmap2
	svc	#0
	pop	{r4, r5, r7, pc}

empty:					@ as at a task switch
	push	{r4, r5, r7, lr}
	mov	r0, r9
	mov	r1, #0x10000
	mov	r2, #0
	mov	r3, #0x32		@ MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED
	mvn	r4, #0
	mov	r5, #0
	mov	r7, #192
	svc	#0
	pop	{r4, r5, r7, pc}

hot:					@ r1 called 200,000 times
	push	{r4, r5, lr}
	mov	r5, r1
	ldr	r4, =200000
1:	blx	r5
	subs	r4, r4, #1
	bne	1b
	pop	{r4, r5, pc}

@ (the same first word in each: Tarmac checks only a chunk's first word
@ when it enters it from its dispatcher, so the difference is later)
code1:	mov	r0, #0
	add	r0, r0, #1
	bx	lr
code2:	mov	r0, #0
	add	r0, r0, #2
	bx	lr
code3:	mov	r0, #0
	add	r0, r0, #3
	bx	lr
code4:	mov	r0, #0
	add	r0, r0, #4
	bx	lr
namea:	.asciz	"task a"
	.align 2
nameb:	.asciz	"task b"
	.align 2
hexd:	.ascii	"0123456789abcdef"
	.align 2
pass:	.ascii	"PASS two-tasks\n\0"
	.align 2
fail:	.ascii	"FAIL two-tasks: ? ?\n\0"
	.align 2
	.ltorg

@ pwrite-code.s
@ Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
@ Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
@
@ Code in a shared file (a memfd, as RISC OS on Linux keeps each task's
@ memory), changed by pwrite64 rather than through the mapping: the new code
@ must run. Each case maps the file, runs a routine in it 200,000 times (so it
@ is translated), then:
@   bit 1  pwrite64 while the file is mapped (the current task's file)
@   bit 2  the mapping emptied (anonymous PROT_NONE, as a task switch does),
@          pwrite64, the file mapped again (a task written while paged out)
@ (bit 0: the first version gave the wrong answer). At 0x40000000 (16 KB
@ aligned: on macOS the block maps the file itself) and at 0x40101000 (not:
@ indirect pages, through the file's window, as on Windows always).
@ Prints PASS or FAIL with the failed bits of each case; exit 0 or 1.
	.syntax unified
	.arm
	.text
	.globl _start
_start:
	adr	r0, name
	mov	r1, #0
	ldr	r7, =385		@ memfd_create
	svc	#0
	mov	r8, r0
	mov	r0, r8
	mov	r1, #0x10000
	mov	r7, #93			@ ftruncate
	svc	#0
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
	mov	r2, #18
	mov	r7, #4			@ write
	svc	#0
	mov	r0, #0
	b	quit
failed:
	adr	r1, fail
	and	r0, r10, #15
	add	r0, r0, #'0'
	strb	r0, [r1, #19]
	mov	r0, r10, lsr #4
	add	r0, r0, #'0'
	strb	r0, [r1, #21]
	mov	r0, #1
	mov	r2, #23
	mov	r7, #4
	svc	#0
	mov	r0, #1
quit:
	ldr	r7, =248		@ exit_group
	svc	#0

onecase:
	push	{r4-r7, r11, lr}
	mov	r11, #0
	adr	r1, code1
	mov	lr, pc
	b	put
	mov	lr, pc
	b	mapfile
	mov	lr, pc
	b	hot
	cmp	r0, #1
	orrne	r11, r11, #1
	adr	r1, code2
	mov	lr, pc
	b	put
	blx	r9
	cmp	r0, #2
	orrne	r11, r11, #2
	mov	lr, pc
	b	hot
	mov	r0, r9			@ emptied, as at a task switch
	mov	r1, #0x4000
	mov	r2, #0
	mov	r3, #0x32		@ MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED
	mvn	r4, #0
	mov	r5, #0
	mov	r7, #192		@ mmap2
	svc	#0
	adr	r1, code3
	mov	lr, pc
	b	put
	mov	lr, pc
	b	mapfile
	blx	r9
	cmp	r0, #3
	orrne	r11, r11, #4
	mov	r0, r9
	mov	r1, #0x4000
	mov	r7, #91			@ munmap
	svc	#0
	mov	r0, r11
	pop	{r4-r7, r11, pc}

put:					@ pwrite64(fd, r1, 8, offset 0)
	push	{r4, r5, r7, lr}
	mov	r0, r8
	mov	r2, #8
	mov	r3, #0
	mov	r4, #0
	mov	r5, #0
	mov	r7, #181
	svc	#0
	pop	{r4, r5, r7, pc}

mapfile:				@ the file at r9, shared, read/write/execute
	push	{r4, r5, r7, lr}
	mov	r0, r9
	mov	r1, #0x4000
	mov	r2, #7
	mov	r3, #0x11		@ MAP_SHARED | MAP_FIXED
	mov	r4, r8
	mov	r5, #0
	mov	r7, #192
	svc	#0
	pop	{r4, r5, r7, pc}

hot:
	push	{r4, lr}
	ldr	r4, =200000
1:	blx	r9
	subs	r4, r4, #1
	bne	1b
	pop	{r4, pc}

code1:	mov	r0, #1
	bx	lr
code2:	mov	r0, #2
	bx	lr
code3:	mov	r0, #3
	bx	lr
name:	.asciz	"task"
	.align 2
pass:	.ascii	"PASS pwrite-code\n\0"
	.align 2
fail:	.ascii	"FAIL pwrite-code: ? ?\n\0"
	.align 2
	.ltorg

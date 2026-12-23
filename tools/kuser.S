@ kuser.S
@ Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
@ Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
@
@ The kuser helper page at 0xFFFF0000, as Documentation/arm/kernel_user_helpers.rst
@ specifies. Assembled by tools/gen-kuser.sh into engine/kuser_page.h.
	.syntax unified
	.arm
	.org 0xD00
sigreturn_trampoline:		@ 0xFFFF0D00: lr for handlers without SA_RESTORER
	mov	r7, #173		@ rt_sigreturn
	svc	#0

	.org 0xE00
cmpxchg_body:			@ returns r0 = 0 and C set if *ptr was old and is now new
	dmb	ish
1:	ldrex	r3, [r2]
	subs	r3, r3, r0
	strexeq	r3, r1, [r2]
	teqeq	r3, #1
	beq	1b
	rsbs	r0, r3, #0
	dmb	ish
	bx	lr

cmpxchg64_body:			@ the same for 64-bit values; clobbers r3 and the flags
	push	{r4, r5, r6, r7}
	ldrd	r4, r5, [r0]
	ldrd	r6, r7, [r1]
	dmb	ish
1:	ldrexd	r0, r1, [r2]
	eors	r3, r0, r4
	eorseq	r3, r1, r5
	strexdeq r3, r6, r7, [r2]
	teqeq	r3, #1
	beq	1b
	rsbs	r0, r3, #0
	dmb	ish
	pop	{r4, r5, r6, r7}
	bx	lr

	.org 0xF60
kuser_cmpxchg64:		@ 0xFFFF0F60: r0 = &old, r1 = &new, r2 = ptr
	b	cmpxchg64_body
	.org 0xFA0
kuser_memory_barrier:		@ 0xFFFF0FA0
	dmb	ish
	bx	lr
	.org 0xFC0
kuser_cmpxchg:			@ 0xFFFF0FC0: r0 = old, r1 = new, r2 = ptr
	b	cmpxchg_body
	.org 0xFE0
kuser_get_tls:			@ 0xFFFF0FE0: exactly two words (the HAL checks 0FE0/0FE4)
	mrc	p15, 0, r0, c13, c0, 3
	bx	lr
	.org 0xFFC
kuser_helper_version:
	.word	5


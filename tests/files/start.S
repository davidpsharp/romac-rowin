.syntax unified
.arm
.globl start_arm
.type start_arm,%function
start_arm: ldr r12,=_start
 bx r12
.ltorg
.section .note.GNU-stack,"",%progbits

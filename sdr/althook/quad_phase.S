.syntax unified
.thumb
.cpu cortex-m7

#include "quad_phase.inc"

.text
.p2align 3
.global quad_iq16_phase
.type quad_iq16_phase, %function
.thumb_func
quad_iq16_phase:
    cbz r2, .Lempty
    push.w {r4, r8-r11, lr}
    ldr r12, [r3]
    ldr lr, =quad_angle
.Lsample:
    ldr.w r4, [r0], #4
    subs r2, r2, #1
    phase r4, r12
    mov r12, r4
    bne .Lsample
    str r12, [r3]
    pop.w {r4, r8-r11, pc}
.Lempty:
    bx lr
.size quad_iq16_phase, .-quad_iq16_phase
.section .note.GNU-stack,"",%progbits

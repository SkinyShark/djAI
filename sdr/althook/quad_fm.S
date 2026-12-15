.syntax unified
.thumb
.cpu cortex-m7

// QuadFusion's combining kernel, run on the Sparrow2 CP (rk_cp_fusion.c via quad8_iq_ring).
// IQ8X4 (Phase D): one 8-byte record per sample, chain a = I byte 2a, Q byte 2a + 1.
// SXTB16 splits each word into int16 lane pairs, so the packed MAC stays two-lane:
//   r10 = I0|I1, r8 = Q0|Q1, r11 = I2|I3, r9 = Q2|Q3
// against lanes r4 = wI0|wI1, r5 = wQ0|wQ1, r6 = wI2|wI3, r7 = wQ2|wQ3 (quad8_lanes).
//   Re = sum I*wI - sum Q*wQ, Im = sum I*wQ + sum Q*wI  (x * w)
// |x| <= 128 and sum |w| <= 8192 bound both parts by 2^20; >> 6 gives the int16 IQ16 scale.
// The dump engine's >> 4 rounds down, so every byte sits ~0.47 LSB low (upstream,
// measured on recordings 2026-12-10). quad8_lanes folds that into one packed term per block,
// lanes[4], which the kernel keeps at [sp] and adds with QADD16 (2 instructions a sample).
.macro sample8 cur, avg=0
    .if \avg
    // 20 MHz: the byte-wise mean of the two 8-byte records of a 16-byte step (as quad8_copy)
    ldrd r10, r11, [r0, #8]
    ldrd r8, r9, [r0], #16
    shadd8 r8, r8, r10
    shadd8 r9, r9, r11
    .else
    ldrd r8, r9, [r0], #8
    .endif
    sxtb16 r10, r8
    sxtb16 r8, r8, ror #8
    sxtb16 r11, r9
    sxtb16 r9, r9, ror #8
    smuad \cur, r10, r4
    smuad r10, r10, r5
    smlad \cur, r11, r6, \cur
    smlad r10, r11, r7, r10
    smuad r11, r8, r5
    smlad r10, r8, r4, r10
    smlad r11, r9, r7, r11
    smlad r10, r9, r6, r10
    subs r2, r2, #1
    sub.w \cur, \cur, r11
    ldr r11, [sp]
    lsl.w r10, r10, #10
    pkhtb \cur, r10, \cur, asr #6
    qadd16 \cur, \cur, r11
    // the combined sample itself; the AP takes its phase (quad_phase.S)
    str.w \cur, [r1], #4
.endm

.text
// quad8_iq(rec r0, out r1, n r2, lanes r3, previous [sp]); n > 0 any count. Writes n combined
// samples (Im << 16 | Re, int16), 4 bytes each; one sample a turn keeps the code small (ITCM).
.macro kernel_iq name, avg
.p2align 3
.global \name
.type \name, %function
.thumb_func
\name:
    cmp r2, #0
    beq .Lempty\@
    push.w {r4-r11, lr}
    ldr r8, [r3, #16]
    sub sp, #8
    str r8, [sp]
    ldr r12, [sp, #44]
    ldm r3, {r4-r7}
.Lloop\@:
    pld [r0, #(96 + 96 * \avg)]
    sample8 r3, \avg
    bne .Lloop\@
    str r3, [r12]
    add sp, #8
    pop.w {r4-r11, pc}
.Lempty\@:
    bx lr
.size \name, .-\name
.endm
kernel_iq quad8_iq, 0
kernel_iq quad8_iq_avg, 1
.section .note.GNU-stack,"",%progbits

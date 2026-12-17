.macro phase cur, prev, store=1
    smusdx r9, \prev, \cur
    smuad r10, \prev, \cur
    eor.w r8, r9, r9, asr #31
    eor.w r11, r10, r10, asr #31
    orr.w r8, r8, r11
    // CLZ of zero is 32 on ARM. Shift 31 preserves axes and diagonals
    // for the only remaining coordinates, 0 and -1.
    clz r8, r8
    sub.w r8, r8, #1
    lsl.w r9, r9, r8
    lsl.w r10, r10, r8
    lsr.w r9, r9, #26
    lsr.w r10, r10, #26
    orr.w r9, r10, r9, lsl #6
    ldrb.w r9, [lr, r9]
    .if \store
    strb.w r9, [r1], #1
    .endif
.endm

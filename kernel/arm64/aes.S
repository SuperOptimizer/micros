/* What aes.S has for x86-64: AES by the processor's own instructions, for crypt.c, which asks first whether it has them (crypt_can).
   AESE begins with the round's key where x86's AESENC ends with it; so the same keys do, one step apart. Interrupts are off: the vector registers are a program's,
   and are as they were when these return. */
    .arch armv8.2-a+crypto
    .text

    .globl aes_one              /* (keys, rounds, in, out): one block, enciphered */
aes_one:
    stp q0, q1, [sp, #-32]!
    ld1 {v0.16b}, [x2]
    sub w1, w1, #1
1:  ld1 {v1.16b}, [x0], #16
    aese v0.16b, v1.16b
    cbz w1, 2f
    aesmc v0.16b, v0.16b
    sub w1, w1, #1
    b 1b
2:  ld1 {v1.16b}, [x0]
    eor v0.16b, v0.16b, v1.16b
    st1 {v0.16b}, [x3]
    ldp q0, q1, [sp], #32
    ret

    .macro next                 /* the next block's tweak: twice this one, in GF(2^128) */
    asr x11, x10, #63
    and x11, x11, x14
    extr x10, x10, x9, #63
    eor x9, x11, x9, lsl #1
    .endm
    .macro take n, t            /* its tweak is kept in vT */
    fmov d\t, x9
    mov v\t\().d[1], x10
    next
    eor v\n\().16b, v\n\().16b, v\t\().16b
    .endm
    /* XTS (keys, rounds, tweak, in, out, blocks): the tweak is that of the first block, and then of the one after the last */
    .macro xts name, op, mix
    .globl \name
\name:
    sub sp, sp, #144
    stp q0, q1, [sp]
    stp q2, q3, [sp, #32]
    stp q4, q5, [sp, #64]
    stp q6, q7, [sp, #96]
    str q16, [sp, #128]
    ldp x9, x10, [x2]
    mov x14, #0x87
1:  cmp x5, #4
    b.lo 5f
    ld1 {v0.16b, v1.16b, v2.16b, v3.16b}, [x3], #64
    take 0, 4
    take 1, 5
    take 2, 6
    take 3, 7
    mov x12, x0
    sub w13, w1, #1
2:  ld1 {v16.16b}, [x12], #16
    \op v0.16b, v16.16b
    \op v1.16b, v16.16b
    \op v2.16b, v16.16b
    \op v3.16b, v16.16b
    cbz w13, 3f
    \mix v0.16b, v0.16b
    \mix v1.16b, v1.16b
    \mix v2.16b, v2.16b
    \mix v3.16b, v3.16b
    sub w13, w13, #1
    b 2b
3:  ld1 {v16.16b}, [x12]
    eor v0.16b, v0.16b, v16.16b
    eor v1.16b, v1.16b, v16.16b
    eor v2.16b, v2.16b, v16.16b
    eor v3.16b, v3.16b, v16.16b
    eor v0.16b, v0.16b, v4.16b
    eor v1.16b, v1.16b, v5.16b
    eor v2.16b, v2.16b, v6.16b
    eor v3.16b, v3.16b, v7.16b
    st1 {v0.16b, v1.16b, v2.16b, v3.16b}, [x4], #64
    sub x5, x5, #4
    b 1b
5:  cbz x5, 9f
    ld1 {v0.16b}, [x3], #16
    take 0, 4
    mov x12, x0
    sub w13, w1, #1
6:  ld1 {v16.16b}, [x12], #16
    \op v0.16b, v16.16b
    cbz w13, 7f
    \mix v0.16b, v0.16b
    sub w13, w13, #1
    b 6b
7:  ld1 {v16.16b}, [x12]
    eor v0.16b, v0.16b, v16.16b
    eor v0.16b, v0.16b, v4.16b
    st1 {v0.16b}, [x4], #16
    sub x5, x5, #1
    b 5b
9:  stp x9, x10, [x2]
    ldp q0, q1, [sp]
    ldp q2, q3, [sp, #32]
    ldp q4, q5, [sp, #64]
    ldp q6, q7, [sp, #96]
    ldr q16, [sp, #128]
    add sp, sp, #144
    ret
    .endm
    xts aes_xts_in, aese, aesmc
    xts aes_xts_out, aesd, aesimc

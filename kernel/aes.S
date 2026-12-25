/* AES by the processor's own instructions, for crypt.c: with round keys (16 bytes each), so many rounds. Written as bytes, as not every assembler knows them.
   Interrupts are off: the vector registers are a program's, and are as they were when these return. */
    .text
    .macro aes op, key, to      /* aesenc 0xdc, aesenclast 0xdd, aesdec 0xde, aesdeclast 0xdf */
    .byte 0x66, 0x0f, 0x38, \op, 0xc0 + 8 * \to + \key
    .endm
    .macro four op
    aes \op, 7, 0
    aes \op, 7, 1
    aes \op, 7, 2
    aes \op, 7, 3
    .endm

    .globl aes_one              /* (keys, rounds, in, out): one block, enciphered */
aes_one:
    sub $40, %rsp
    movups %xmm0, (%rsp)
    movups %xmm7, 16(%rsp)
    movups (%rdx), %xmm0
    movups (%rdi), %xmm7
    pxor %xmm7, %xmm0
1:  add $16, %rdi
    movups (%rdi), %xmm7
    dec %esi
    jz 2f
    aes 0xdc, 7, 0
    jmp 1b
2:  aes 0xdd, 7, 0
    movups %xmm0, (%rcx)
    movups (%rsp), %xmm0
    movups 16(%rsp), %xmm7
    add $40, %rsp
    ret

    .macro next                 /* the next block's tweak: twice this one, in GF(2^128) */
    mov %r10, %r11
    sar $63, %r11
    and $0x87, %r11d
    shld $1, %rax, %r10
    add %rax, %rax
    xor %r11, %rax
    .endm
    .macro take n
    mov %rax, 80 + 16 * \n(%rsp)
    mov %r10, 88 + 16 * \n(%rsp)
    next
    movups 16 * \n(%rcx), %xmm\n
    movups 80 + 16 * \n(%rsp), %xmm7
    pxor %xmm7, %xmm\n
    .endm
    .macro give n
    movups 80 + 16 * \n(%rsp), %xmm7
    pxor %xmm7, %xmm\n
    movups %xmm\n, 16 * \n(%r8)
    .endm
    /* XTS (keys, rounds, tweak, in, out, blocks): the tweak is that of the first block, and then of the one after the last */
    .macro xts name, op, last
    .globl \name
\name:
    push %rbx
    sub $144, %rsp
    movups %xmm0, (%rsp)
    movups %xmm1, 16(%rsp)
    movups %xmm2, 32(%rsp)
    movups %xmm3, 48(%rsp)
    movups %xmm7, 64(%rsp)
    mov (%rdx), %rax
    mov 8(%rdx), %r10
1:  cmp $4, %r9
    jb 5f
    take 0
    take 1
    take 2
    take 3
    movups (%rdi), %xmm7
    pxor %xmm7, %xmm0
    pxor %xmm7, %xmm1
    pxor %xmm7, %xmm2
    pxor %xmm7, %xmm3
    mov %rdi, %rbx
    mov %esi, %r11d
2:  add $16, %rbx
    movups (%rbx), %xmm7
    dec %r11d
    jz 3f
    four \op
    jmp 2b
3:  four \last
    give 0
    give 1
    give 2
    give 3
    add $64, %rcx
    add $64, %r8
    sub $4, %r9
    jmp 1b
5:  test %r9, %r9
    jz 9f
    take 0
    movups (%rdi), %xmm7
    pxor %xmm7, %xmm0
    mov %rdi, %rbx
    mov %esi, %r11d
6:  add $16, %rbx
    movups (%rbx), %xmm7
    dec %r11d
    jz 7f
    aes \op, 7, 0
    jmp 6b
7:  aes \last, 7, 0
    give 0
    add $16, %rcx
    add $16, %r8
    dec %r9
    jmp 5b
9:  mov %rax, (%rdx)
    mov %r10, 8(%rdx)
    movups (%rsp), %xmm0
    movups 16(%rsp), %xmm1
    movups 32(%rsp), %xmm2
    movups 48(%rsp), %xmm3
    movups 64(%rsp), %xmm7
    add $144, %rsp
    pop %rbx
    ret
    .endm
    xts aes_xts_in, 0xdc, 0xdd
    xts aes_xts_out, 0xde, 0xdf

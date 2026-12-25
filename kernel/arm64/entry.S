/* Where the kernel starts, where exceptions come in, and where one thread's stack is left for another's: ../entry.S for AArch64. */
    .arch armv8.2-a+fp+simd

    .section .text.head, "ax"
    .globl _head
_head:                          /* Linux's image header (Documentation/arch/arm64/booting.rst): boot loaders look for it */
    b _start
    .long 0
    .quad 0                     /* from a 2 MiB boundary, at 0 */
    .quad __image_size
    .quad 0xa                   /* little-endian, 4 KiB pages, anywhere in memory */
    .quad 0, 0, 0
    .ascii "ARM\x64"
    .long 0

#define MAIR 0x040444ff         /* 0: memory; 1: write-combining; 2, 3: devices */
/* 47 bits below, 48 above (so that the table's index is the address's, as on x86-64), 4 KiB pages, inner shareable, write-back */
#define TCR  (17 | 16 << 16 | 1 << 8 | 1 << 10 | 3 << 12 | 1 << 24 | 1 << 26 | 3 << 28 | 2 << 30)
#define BLOCK 0x701             /* memory, inner shareable, used, 2 MiB */

    .macro sym reg, name        /* where it is now, whatever is mapped */
    adrp \reg, \name
    add \reg, \reg, :lo12:\name
    .endm

/* From EL2, if it is that, to EL1; everything a processor needs before it can turn translation on. Uses x9, x10. Returns to x30. */
cpu_low:
    mrs x9, CurrentEL
    cmp x9, #8
    b.ne 1f
    mov x9, #(1 << 31)          /* EL1 is AArch64 */
    msr hcr_el2, x9
    isb                         /* (a kernel before us may have left EL2 with EL1's view of its registers) */
    mrs x9, cnthctl_el2
    orr x9, x9, #3              /* the counter and timer are EL1's */
    msr cnthctl_el2, x9
    msr cntvoff_el2, xzr
    mov x9, #0x33ff             /* vector instructions do not trap */
    msr cptr_el2, x9
    msr hstr_el2, xzr
    msr vttbr_el2, xzr
    mrs x9, midr_el1
    msr vpidr_el2, x9
    mrs x9, mpidr_el1
    msr vmpidr_el2, x9
    mrs x9, id_aa64pfr0_el1
    ubfx x9, x9, #24, #4
    cbz x9, 2f
    mrs x9, S3_4_C12_C9_5       /* ICC_SRE_EL2: the interrupt controller's registers, for EL1 as well */
    mov x10, #9
    orr x9, x9, x10
    msr S3_4_C12_C9_5, x9
    isb
2:  mov x9, #0x0800
    movk x9, #0x30d0, lsl #16   /* SCTLR_EL1 with everything off */
    msr sctlr_el1, x9
    mov x9, #0x3c5
    msr spsr_el2, x9
    msr elr_el2, x30
    eret
1:  msr daifset, #15
    ret

/* Translation on, with the table at x0 for both halves. Uses x9, x10. */
mmu_on:
    ldr x9, =MAIR
    msr mair_el1, x9
    ldr x9, =TCR
    mrs x10, id_aa64mmfr0_el1
    bfi x9, x10, #32, #3        /* as many bits of physical address as there are */
    mrs x10, id_aa64mmfr1_el1
    tst x10, #0xf
    b.eq 1f
    orr x9, x9, #(1 << 39)      /* pages are marked as used by the hardware */
1:  msr tcr_el1, x9
    msr ttbr0_el1, x0
    msr ttbr1_el1, x0
    dsb sy
    isb
    tlbi vmalle1
    dsb nsh
    ic iallu
    dsb nsh
    isb
    /* MMU, caches; SP alignment; programs may use dc zva, read CTR_EL0, keep their code coherent, wait with wfe and wfi; no PAN by itself */
    ldr x9, =0x34d5d91d
    msr sctlr_el1, x9
    isb
    ret

_start:                         /* from the boot loader: x0 = the device tree (physical), translation off */
    mov x20, x0
    bl cpu_low
    /* Our zeroed memory, tables among it: what the caches may hold of it from before is dropped, then it is written past them. */
    sym x1, __bss_start
    sym x2, __kernel_end
    mov x3, x1
1:  dc ivac, x3
    add x3, x3, #64             /* (no processor here has shorter lines) */
    cmp x3, x2
    b.lo 1b
    dsb sy
1:  stp xzr, xzr, [x1], #16
    cmp x1, x2
    b.lo 1b
    /* The first tables: the image where it is, and where it is linked, in 2 MiB pages. boot.c makes better ones. */
    sym x0, boot_tables         /* the top; [1] below: 1 GiB entries, low; [2] 2 MiB, low; [3] 1 GiB, high; [4] 2 MiB, high */
    sym x4, __kernel_start      /* physical */
    mov x21, x4
    add x5, x0, #0x1000
    add x6, x0, #0x2000
    orr x7, x5, #3
    ubfx x8, x4, #39, #8
    str x7, [x0, x8, lsl #3]
    orr x7, x6, #3
    ubfx x8, x4, #30, #9
    str x7, [x5, x8, lsl #3]
    add x5, x0, #0x3000
    add x7, x0, #0x4000
    orr x8, x5, #3
    str x8, [x0, #(511 * 8)]
    orr x8, x7, #3
    str x8, [x5, #(510 * 8)]
    sub x2, x2, x4
    ldr x8, =BLOCK
    orr x8, x8, x4
    ubfx x9, x4, #21, #9
    mov x10, #0
1:  add x11, x9, x10
    str x8, [x6, x11, lsl #3]   /* (the image does not cross a gigabyte: checked in boot.c) */
    str x8, [x7, x10, lsl #3]
    add x8, x8, #0x200000
    add x10, x10, #1
    cmp x2, x10, lsl #21
    b.hi 1b
    bl mmu_on
    ldr x1, =2f
    br x1
2:  ldr x1, =boot_stack_top     /* at home */
    mov sp, x1
    msr spsel, #1
    ldr x1, =vectors
    msr vbar_el1, x1
    msr tpidr_el1, xzr
    msr sp_el0, xzr
    isb
    mov x0, x20
    mov x1, x21
    mov x29, xzr
    mov x30, xzr
    bl arm_boot                 /* the BootInfo's physical address */
    mov x29, xzr
    bl kmain
1:  wfi
    b 1b
    .ltorg

/* void tables_set(uint64_t root): from now on those, for both halves. Runs where the image is in physical memory: called through its low mapping, which
   the old and the new tables both have. No translation of the old ones is left when the new come, as the pages differ in size. */
    .globl tables_set
tables_set:
    msr ttbr0_el1, x0           /* (the same addresses there: global ones of either size, so everything goes below) */
    dsb sy
    isb
    msr ttbr1_el1, x0
    isb
    tlbi vmalle1
    dsb nsh
    isb
    ret

/* Another processor, from PSCI: x0 = the physical address of a Start (smp.c): tables, stack, Cpu, where to go */
    .globl ap_start
ap_start:
    mov x20, x0
    bl cpu_low
    ldr x0, [x20]
    ldp x21, x22, [x20, #8]
    ldr x23, [x20, #24]
    bl mmu_on
    ldr x1, =1f
    br x1
1:  msr spsel, #1
    mov sp, x21
    ldr x1, =vectors
    msr vbar_el1, x1
    msr sp_el0, xzr
    isb
    mov x0, x22
    mov x29, xzr
    mov x30, xzr
    br x23
    .ltorg

/* ---- exceptions ---- */
#define F_SP   248
#define F_PC   256
#define F_VEC  272
#define F_SIZE 336

    .text
    .macro vector kind, el
    .balign 128
    sub sp, sp, #F_SIZE
    stp x0, x1, [sp]
    stp x2, x3, [sp, #16]
    mov x1, #\kind
    b save_el\el
    .endm

    .balign 2048
    .globl vectors
vectors:                        /* 0 synchronous, 1 interrupt, 2 fast one, 3 system error */
    vector 4, 1                 /* on the other stack pointer, which the kernel does not use */
    vector 5, 1
    vector 6, 1
    vector 7, 1
    vector 0, 1
    vector 1, 1
    vector 2, 1
    vector 3, 1
    vector 0, 0
    vector 1, 0
    vector 2, 0
    vector 3, 0
    vector 4, 0                 /* a 32-bit program: there are none */
    vector 5, 0
    vector 6, 0
    vector 7, 0

    .macro save_rest
    stp x4, x5, [sp, #32]
    stp x6, x7, [sp, #48]
    stp x8, x9, [sp, #64]
    stp x10, x11, [sp, #80]
    stp x12, x13, [sp, #96]
    stp x14, x15, [sp, #112]
    stp x16, x17, [sp, #128]
    stp x18, x19, [sp, #144]
    stp x20, x21, [sp, #160]
    stp x22, x23, [sp, #176]
    stp x24, x25, [sp, #192]
    stp x26, x27, [sp, #208]
    stp x28, x29, [sp, #224]
    .endm

save_el1:
    save_rest
    add x2, sp, #F_SIZE
    stp x30, x2, [sp, #240]
    mrs x2, elr_el1
    mrs x3, spsr_el1
    stp x2, x3, [sp, #F_PC]
    mov x0, sp
    bl arm_trap_kernel          /* (x29 is as it was: a backtrace goes on through it) */
    ldp x2, x3, [sp, #F_PC]
    msr elr_el1, x2
    msr spsr_el1, x3
    ldp x4, x5, [sp, #32]
    ldp x6, x7, [sp, #48]
    ldp x8, x9, [sp, #64]
    ldp x10, x11, [sp, #80]
    ldp x12, x13, [sp, #96]
    ldp x14, x15, [sp, #112]
    ldp x16, x17, [sp, #128]
    ldp x18, x19, [sp, #144]
    ldp x20, x21, [sp, #160]
    ldp x22, x23, [sp, #176]
    ldp x24, x25, [sp, #192]
    ldp x26, x27, [sp, #208]
    ldp x28, x29, [sp, #224]
    ldr x30, [sp, #240]
    ldp x0, x1, [sp]
    ldp x2, x3, [sp, #16]
    add sp, sp, #F_SIZE
    eret

save_el0:
    save_rest
    mrs x2, sp_el0
    stp x30, x2, [sp, #240]
    mrs x2, elr_el1
    mrs x3, spsr_el1
    stp x2, x3, [sp, #F_PC]
    mrs x2, tpidr_el1
    ldr x2, [x2, #32]           /* Cpu.cur */
    msr sp_el0, x2              /* this_thread() */
    mov x29, xzr
    mov x30, xzr
    mov x0, sp
    bl arm_trap_user
user_return:                    /* sp = a Frame at the top of the thread's stack, interrupts off */
    ldr x2, [sp, #F_SP]
    msr sp_el0, x2
    ldp x2, x3, [sp, #F_PC]
    msr elr_el1, x2
    msr spsr_el1, x3
    ldp x4, x5, [sp, #32]
    ldp x6, x7, [sp, #48]
    ldp x8, x9, [sp, #64]
    ldp x10, x11, [sp, #80]
    ldp x12, x13, [sp, #96]
    ldp x14, x15, [sp, #112]
    ldp x16, x17, [sp, #128]
    ldp x18, x19, [sp, #144]
    ldp x20, x21, [sp, #160]
    ldp x22, x23, [sp, #176]
    ldp x24, x25, [sp, #192]
    ldp x26, x27, [sp, #208]
    ldp x28, x29, [sp, #224]
    ldr x30, [sp, #240]
    ldp x0, x1, [sp]
    ldp x2, x3, [sp, #16]
    add sp, sp, #F_SIZE
    eret

/* void user_go(Frame *top): into a program with what is there; it is where the thread's stack ends */
    .globl user_go
user_go:
    mov sp, x0
    b user_return

/* long ucopy(void *dst, const void *src, size_t n): a copy to or from a process's memory, which may not be there. A fault anywhere between ucopy and
   ucopy_end that nothing can be done about goes on at ucopy_fixup (proc.c). */
    .globl ucopy, ucopy_end, ucopy_fixup
    .balign 64
ucopy:
    subs x2, x2, #32
    b.lo 2f
1:  ldp x3, x4, [x1]
    ldp x5, x6, [x1, #16]
    stp x3, x4, [x0]
    stp x5, x6, [x0, #16]
    add x1, x1, #32
    add x0, x0, #32
    subs x2, x2, #32
    b.hs 1b
2:  add x2, x2, #32
    tbz x2, #4, 3f
    ldp x3, x4, [x1], #16
    stp x3, x4, [x0], #16
3:  tbz x2, #3, 4f
    ldr x3, [x1], #8
    str x3, [x0], #8
4:  and x2, x2, #7
    cbz x2, 6f
5:  ldrb w3, [x1], #1
    strb w3, [x0], #1
    subs x2, x2, #1
    b.ne 5b
ucopy_end:
6:  mov x0, #0
    ret
ucopy_fixup:
    mov x0, #-1
    ret

/* void ctx_switch(uint64_t *save_sp, uint64_t sp): as in ../entry.S; and this_thread() is the new one from here on */
    .globl ctx_switch
ctx_switch:
    stp x29, x30, [sp, #-96]!
    stp x19, x20, [sp, #16]
    stp x21, x22, [sp, #32]
    stp x23, x24, [sp, #48]
    stp x25, x26, [sp, #64]
    stp x27, x28, [sp, #80]
    mov x2, sp
    str x2, [x0]
    mov sp, x1
    mrs x2, tpidr_el1
    ldr x2, [x2, #32]
    msr sp_el0, x2
    ldp x19, x20, [sp, #16]
    ldp x21, x22, [sp, #32]
    ldp x23, x24, [sp, #48]
    ldp x25, x26, [sp, #64]
    ldp x27, x28, [sp, #80]
    ldp x29, x30, [sp], #96
    ret

/* a new thread's first return: x19 = its Thread */
    .globl thread_entry
thread_entry:
    mov x0, x19
    mov x29, xzr
    mov x30, xzr
    bl thread_main
    brk #0

    .globl xsave, xrstor
xsave:
    stp q0, q1, [x0]
    stp q2, q3, [x0, #32]
    stp q4, q5, [x0, #64]
    stp q6, q7, [x0, #96]
    stp q8, q9, [x0, #128]
    stp q10, q11, [x0, #160]
    stp q12, q13, [x0, #192]
    stp q14, q15, [x0, #224]
    stp q16, q17, [x0, #256]
    stp q18, q19, [x0, #288]
    stp q20, q21, [x0, #320]
    stp q22, q23, [x0, #352]
    stp q24, q25, [x0, #384]
    stp q26, q27, [x0, #416]
    stp q28, q29, [x0, #448]
    stp q30, q31, [x0, #480]
    mrs x1, fpsr
    mrs x2, fpcr
    add x0, x0, #512
    stp w1, w2, [x0]
    ret
xrstor:
    ldp q0, q1, [x0]
    ldp q2, q3, [x0, #32]
    ldp q4, q5, [x0, #64]
    ldp q6, q7, [x0, #96]
    ldp q8, q9, [x0, #128]
    ldp q10, q11, [x0, #160]
    ldp q12, q13, [x0, #192]
    ldp q14, q15, [x0, #224]
    ldp q16, q17, [x0, #256]
    ldp q18, q19, [x0, #288]
    ldp q20, q21, [x0, #320]
    ldp q22, q23, [x0, #352]
    ldp q24, q25, [x0, #384]
    ldp q26, q27, [x0, #416]
    ldp q28, q29, [x0, #448]
    ldp q30, q31, [x0, #480]
    add x0, x0, #512
    ldp w1, w2, [x0]
    msr fpsr, x1
    msr fpcr, x2
    ret

/* ---- lib.c's, for this processor ---- */
    .globl memcpy, memmove, memset
    .balign 64
memcpy:
    mov x7, x0
    subs x2, x2, #32
    b.lo 2f
1:  ldp x3, x4, [x1]
    ldp x5, x6, [x1, #16]
    stp x3, x4, [x7]
    stp x5, x6, [x7, #16]
    add x1, x1, #32
    add x7, x7, #32
    subs x2, x2, #32
    b.hs 1b
2:  tbz x2, #4, 3f              /* (the low bits are still those of what is left) */
    ldp x3, x4, [x1], #16
    stp x3, x4, [x7], #16
3:  tbz x2, #3, 4f
    ldr x3, [x1], #8
    str x3, [x7], #8
4:  ands x2, x2, #7
    b.eq 6f
5:  ldrb w3, [x1], #1
    strb w3, [x7], #1
    subs x2, x2, #1
    b.ne 5b
6:  ret
    .balign 64
memmove:
    sub x3, x0, x1
    cmp x3, x2
    b.hs memcpy
    add x1, x1, x2              /* from the end */
    add x7, x0, x2
1:  subs x2, x2, #8
    b.lo 2f
    ldr x3, [x1, #-8]!
    str x3, [x7, #-8]!
    b 1b
2:  ands x2, x2, #7
    b.eq 4f
3:  ldrb w3, [x1, #-1]!
    strb w3, [x7, #-1]!
    subs x2, x2, #1
    b.ne 3b
4:  ret
    .balign 64
memset:
    mov x7, x0
    and x1, x1, #0xff
    mov x3, #0x0101010101010101
    mul x1, x1, x3
    subs x2, x2, #64
    b.lo 2f
1:  stp x1, x1, [x7]
    stp x1, x1, [x7, #16]
    stp x1, x1, [x7, #32]
    stp x1, x1, [x7, #48]
    add x7, x7, #64
    subs x2, x2, #64
    b.hs 1b
2:  ands x2, x2, #63
    b.eq 5f
3:  subs x2, x2, #8
    b.lo 4f
    str x1, [x7], #8
    b 3b
4:  ands x2, x2, #7
    b.eq 5f
6:  strb w1, [x7], #1
    subs x2, x2, #1
    b.ne 6b
5:  ret

    .bss
    .balign 4096
    .globl boot_tables, boot_stack
boot_tables:
    .skip 5 * 4096
boot_stack:
    .skip 65536
    .globl boot_stack_top
boot_stack_top:

/* The page that every program finds beside its own (the "vDSO"): a small shared library, in which the C library, Go and others look for functions that tell the
   time without a system call. Its headers are written out here, as there is nothing to link. The page before it is time.c's, with what the counter has to be
   multiplied by and added to; both are mapped by vdso.c. */
    .section .rodata
    .globl vdso_image, vdso_image_end, vdso_sigreturn
    .balign 4096
vdso_image:
    .byte 0x7f, 'E', 'L', 'F', 2, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0
    .short 3, 183               /* a shared object, for AArch64 */
    .long 1
    .quad 0, 64, 0              /* no start; the program headers; no sections */
    .long 0
    .short 64, 56, 2, 64, 0, 0
    .long 1, 5                  /* to be loaded: all of it, to read and to run */
    .quad 0, 0, 0, vdso_image_end - vdso_image, vdso_image_end - vdso_image, 4096
    .long 2, 4                  /* the dynamic section */
    .quad v_dynamic - vdso_image, v_dynamic - vdso_image, v_dynamic - vdso_image, v_hash - v_dynamic, v_hash - v_dynamic, 8
    .balign 8
v_dynamic:
    .quad 14, s_name - v_strings
    .quad 4, v_hash - vdso_image
    .quad 5, v_strings - vdso_image
    .quad 6, v_symbols - vdso_image
    .quad 10, v_strings_end - v_strings
    .quad 11, 24
    .quad 0x6ffffff0, v_versym - vdso_image
    .quad 0x6ffffffc, v_verdef - vdso_image
    .quad 0x6ffffffd, 2
    .quad 0, 0
v_hash:                         /* one chain, with all of them */
    .long 1, 5, 1, 0, 2, 3, 4, 0
    .balign 8
v_symbols:
    .quad 0, 0, 0
    .macro function name, at, end
    .long \name - v_strings
    .byte 0x12, 0
    .short 1
    .quad \at - vdso_image, \end - \at
    .endm
    function s_clock_gettime, v_clock_gettime, v_gettimeofday
    function s_gettimeofday, v_gettimeofday, v_clock_getres
    function s_clock_getres, v_clock_getres, vdso_sigreturn
    function s_sigreturn, vdso_sigreturn, vdso_image_end
v_versym:
    .short 0, 2, 2, 2, 2
    .balign 8
v_verdef:
    .short 1, 1, 1, 1           /* the library itself */
    .long 0xdeebfa1, 20, 28, s_name - v_strings, 0
    .short 1, 0, 2, 1           /* what its functions are marked with */
    .long 0x75fcb89, 20, 0, s_version - v_strings, 0
v_strings:
    .byte 0
s_name:
    .asciz "linux-vdso.so.1"
s_version:
    .asciz "LINUX_2.6.39"
s_clock_gettime:
    .asciz "__kernel_clock_gettime"
s_gettimeofday:
    .asciz "__kernel_gettimeofday"
s_clock_getres:
    .asciz "__kernel_clock_getres"
s_sigreturn:
    .asciz "__kernel_rt_sigreturn"
v_strings_end:

    .set DATA, vdso_image - 4096 /* since 1970 to boot, in ns; the counter at boot; ns a tick, with 32 bits after the point; what to add to the time since boot, for clocks 1, 4, 6, and for 7 */
    .balign 16
v_now:                          /* x9 = ns since boot, x10 = the page; as now_ns in time.c. x11, x12 besides */
    adr x10, DATA
    isb
    mrs x9, cntvct_el0
    ldp x11, x12, [x10, #8]
    sub x9, x9, x11
    umulh x11, x9, x12
    mul x9, x9, x12
    extr x9, x11, x9, #32
    ret
    .balign 16
v_clock_gettime:
    cmp w0, #11
    b.hi 2f
    mov w8, #1
    lsl w8, w8, w0
    mov w9, #0x8f3
    tst w8, w9                  /* the date: 0, 5, 11; since boot: 1, 4, 6, 7 */
    b.eq 2f
    mov x13, x30
    bl v_now
    mov x30, x13
    mov w11, #0x821
    tst w8, w11
    ldr x11, [x10]
    b.ne 1f
    tst w8, #0x80
    ldp x11, x12, [x10, #24]    /* (0, but in a time namespace) */
    csel x11, x11, x12, eq
1:  add x9, x9, x11
    mov x11, #0xca00
    movk x11, #0x3b9a, lsl #16
    udiv x12, x9, x11
    msub x9, x12, x11, x9
    stp x12, x9, [x1]
    mov x0, #0
    ret
2:  mov x8, #113                /* a process's or thread's time, or none: the kernel says */
    svc #0
    ret
    .balign 16
v_gettimeofday:
    cbz x0, 1f
    mov x13, x30
    bl v_now
    mov x30, x13
    ldr x11, [x10]
    add x9, x9, x11
    mov x11, #1000
    udiv x9, x9, x11
    mov x11, #0x4240
    movk x11, #0xf, lsl #16
    udiv x12, x9, x11
    msub x9, x12, x11, x9
    stp x12, x9, [x0]
1:  cbz x1, 2f
    str xzr, [x1]
2:  mov x0, #0
    ret
    .balign 16
v_clock_getres:
    mov x8, #114
    svc #0
    ret
    .balign 16
    nop                         /* (who unwinds looks at the instruction before) */
vdso_sigreturn:                 /* what a handler returns to */
    mov x8, #139
    svc #0
vdso_image_end:

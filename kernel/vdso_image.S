/* The page that every program finds beside its own (the "vDSO"): a small shared library, in which the C library, Go and others look for functions that tell the
   time without a system call. Its headers are written out here, as there is nothing to link. The page before it is time.c's, with what the counter has to be
   multiplied by and added to; both are mapped by vdso.c. */
    .section .rodata
    .globl vdso_image, vdso_image_end
    .balign 4096
vdso_image:
    .byte 0x7f, 'E', 'L', 'F', 2, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0
    .short 3, 62                /* a shared object, for x86-64 */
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
    .long 1, 4, 1, 0, 2, 3, 0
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
    function s_gettimeofday, v_gettimeofday, v_time
    function s_time, v_time, vdso_image_end
v_versym:
    .short 0, 2, 2, 2
    .balign 8
v_verdef:
    .short 1, 1, 1, 1           /* the library itself */
    .long 0xdeebfa1, 20, 28, s_name - v_strings, 0
    .short 1, 0, 2, 1           /* what its functions are marked with */
    .long 0x3ae75f6, 20, 0, s_version - v_strings, 0
v_strings:
    .byte 0
s_name:
    .asciz "linux-vdso.so.1"
s_version:
    .asciz "LINUX_2.6"
s_clock_gettime:
    .asciz "__vdso_clock_gettime"
s_gettimeofday:
    .asciz "__vdso_gettimeofday"
s_time:
    .asciz "__vdso_time"
v_strings_end:

    .set DATA, vdso_image - 4096 /* since 1970 to boot, in ns; the counter at boot; ns a tick, with 32 bits after the point; what to add to the time since boot, for clocks 1, 4, 6, and for 7 */
    .balign 16
v_now:                          /* rax = ns since boot; as now_ns in time.c. Only rcx and rdx besides */
    lfence
    rdtsc
    shl $32, %rdx
    or %rdx, %rax
    sub DATA + 8(%rip), %rax
    mulq DATA + 16(%rip)
    shrd $32, %rdx, %rax
    ret
    .balign 16
v_clock_gettime:
    cmp $11, %edi
    ja 2f
    mov %edi, %ecx
    mov $1, %r8d
    shl %cl, %r8d
    test $0x8f3, %r8d           /* the date: 0, 5, 11; since boot: 1, 4, 6, 7 */
    jz 2f
    call v_now
    test $0x821, %r8d
    jnz 3f
    add DATA + 24(%rip), %rax   /* (0, but in a time namespace) */
    test $0x80, %r8d
    jz 1f
    sub DATA + 24(%rip), %rax
    add DATA + 32(%rip), %rax
    jmp 1f
3:  add DATA(%rip), %rax
1:  xor %edx, %edx
    mov $1000000000, %ecx
    div %rcx
    mov %rax, (%rsi)
    mov %rdx, 8(%rsi)
    xor %eax, %eax
    ret
2:  mov $228, %eax              /* a process's or thread's time, or none: the kernel says */
    syscall
    ret
    .balign 16
v_gettimeofday:
    test %rdi, %rdi
    jz 1f
    call v_now
    add DATA(%rip), %rax
    xor %edx, %edx
    mov $1000, %ecx
    div %rcx
    xor %edx, %edx
    mov $1000000, %ecx
    div %rcx
    mov %rax, (%rdi)
    mov %rdx, 8(%rdi)
1:  test %rsi, %rsi
    jz 2f
    movq $0, (%rsi)
2:  xor %eax, %eax
    ret
    .balign 16
v_time:
    call v_now
    add DATA(%rip), %rax
    xor %edx, %edx
    mov $1000000000, %ecx
    div %rcx
    test %rdi, %rdi
    jz 1f
    mov %rax, (%rdi)
1:  ret
vdso_image_end:

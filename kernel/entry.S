/* Where the kernel starts, where interrupts and system calls come in, and where one thread's stack is left for
   another's. */

    .section .text.entry, "ax"
    .globl _start
_start:                         /* from the loader: rdi = BootInfo (physical); see include/bootinfo.h */
    cli
    cld
    lea boot_stack_top(%rip), %rsp
    xor %ebp, %ebp
    call kmain
1:  hlt
    jmp 1b

/* 256 stubs of 16 bytes: stub n is at isr_stubs + 16 n. Each leaves a Frame's vec and err, then the common path saves
   the registers. The kernel is compiled without SSE/AVX, so the general registers are all there is to save. */
    .text
    .globl isr_stubs
    .balign 16
isr_stubs:
    .set vec, 0
    .rept 256
    .balign 16
    .if !(vec == 8 || (vec >= 10 && vec <= 14) || vec == 17 || vec == 21 || vec == 29 || vec == 30)
    pushq $0                    /* the vectors above push an error code themselves */
    .endif
    pushq $vec
    jmp isr_common
    .set vec, vec + 1
    .endr

isr_common:
    testb $3, 24(%rsp)          /* from user mode: its gs out, ours in */
    jz isr_save
    swapgs
isr_save:
    push %r15
    push %r14
    push %r13
    push %r12
    push %r11
    push %r10
    push %r9
    push %r8
    push %rbp
    push %rdi
    push %rsi
    push %rdx
    push %rcx
    push %rbx
    push %rax
    mov %rsp, %rdi
    xor %ebp, %ebp
    cld
    call trap                   /* the stack is 16-aligned here: the CPU aligned it, then 22 words went on */
isr_return:
    pop %rax
    pop %rbx
    pop %rcx
    pop %rdx
    pop %rsi
    pop %rdi
    pop %rbp
    pop %r8
    pop %r9
    pop %r10
    pop %r11
    pop %r12
    pop %r13
    pop %r14
    pop %r15
    testb $3, 24(%rsp)
    jz 1f
    swapgs
1:  add $16, %rsp
    iretq

/* Vector 1: a step, or the debug registers. It has a stack of its own, for it can come where there is none yet: a process may have a word watched, load ss
   from it (which puts the trap off by an instruction) and make a system call, and it is here before that has done anything, gs neither theirs nor ours. In the
   kernel it means only that the kernel touched something watched: nobody is told. From a process it goes on on the thread's stack, as any other. */
    .globl isr_debug
isr_debug:
    testb $3, 8(%rsp)
    jnz 1f
    push %rax
    mov $0xffff0ff0, %eax
    mov %rax, %dr6
    pop %rax
    iretq
1:  swapgs
    push %rax
    mov %rsp, %rax              /* there: rax, rip, cs, rflags, rsp, ss */
    mov %gs:8, %rsp
    pushq 40(%rax)
    pushq 32(%rax)
    pushq 24(%rax)
    pushq 16(%rax)
    pushq 8(%rax)
    pushq $0
    pushq $1
    mov (%rax), %rax
    jmp isr_save

/* A process's `syscall`: rcx = where it goes on, r11 = its flags, interrupts off (FMASK), everything else still its own.
   We build the same Frame an interrupt leaves, on the thread's kernel stack. If the process goes on just where it was, with rcx and r11 as `syscall` left
   them, sysretq takes it back, which is quicker. Else (a signal, a new program, a debugger's flag) the way out is an interrupt's: iretq takes any values
   there are. sysretq to an address that is none would fault in here with the process's stack (Intel's do): such a one goes the other way as well. */
    .globl syscall_entry
syscall_entry:
    swapgs
    mov %rsp, %gs:16
    mov %gs:8, %rsp
    pushq $0x1b                 /* ss */
    pushq %gs:16                /* rsp */
    push %r11                   /* rflags */
    pushq $0x23                 /* cs */
    push %rcx                   /* rip */
    pushq $0                    /* err */
    pushq $0                    /* vec */
    push %r15
    push %r14
    push %r13
    push %r12
    push %r11
    push %r10
    push %r9
    push %r8
    push %rbp
    push %rdi
    push %rsi
    push %rdx
    push %rcx
    push %rbx
    push %rax
    mov %rsp, %rdi
    xor %ebp, %ebp
    call syscall                /* 22 words below a 16-aligned top */
    cli
    mov 16(%rsp), %rcx
    mov 80(%rsp), %r11
    cmp %rcx, 136(%rsp)         /* rip */
    jne isr_return
    cmp %r11, 152(%rsp)         /* rflags */
    jne isr_return
    cmpq $0x23, 144(%rsp)       /* cs */
    jne isr_return
    cmpq $0x1b, 168(%rsp)       /* ss */
    jne isr_return
    mov %rcx, %rax
    shr $47, %rax
    jnz isr_return
    test $0x10100, %r11d        /* RF, TF */
    jnz isr_return
    pop %rax
    pop %rbx
    pop %rcx
    pop %rdx
    pop %rsi
    pop %rdi
    pop %rbp
    pop %r8
    pop %r9
    pop %r10
    pop %r11
    pop %r12
    pop %r13
    pop %r14
    pop %r15
    mov 40(%rsp), %rsp          /* (an NMI or a machine check that comes now has a stack of its own) */
    swapgs
    sysretq

/* void user_enter(Frame *f): into a process for the first time, as if returning to it. Interrupts off. */
    .globl user_enter
user_enter:
    mov %rdi, %rsp
    jmp isr_return

/* long ucopy(void *dst, const void *src, size_t n): a copy to or from a process's memory, which may not be there. The
   page-fault handler knows the two instructions that can fault and continues at ucopy_fixup (proc.c). Long ones by the
   word, as in lib.c. */
    .globl ucopy, ucopy_faultq, ucopy_fault, ucopy_fixup
ucopy:
    mov %rdx, %rcx
    cmp $256, %rdx
    jb ucopy_fault
    shr $3, %rcx
ucopy_faultq:
    rep movsq
    mov %edx, %ecx
    and $7, %ecx
ucopy_fault:
    rep movsb
    xor %eax, %eax
    ret
ucopy_fixup:
    mov $-1, %rax
    ret

/* void ctx_switch(uint64_t *save_sp, uint64_t sp): the callee-saved registers onto this stack, its pointer into *save_sp,
   then the same off the other stack. A new thread's stack is built to look like one that was left here (sched.c). */
    .globl ctx_switch
ctx_switch:
    push %rbp
    push %rbx
    push %r12
    push %r13
    push %r14
    push %r15
    mov %rsp, (%rdi)
    mov %rsi, %rsp
    pop %r15
    pop %r14
    pop %r13
    pop %r12
    pop %rbx
    pop %rbp
    ret

/* a new thread's first return: r12 = its Thread */
    .globl thread_entry
thread_entry:
    mov %r12, %rdi
    xor %ebp, %ebp
    call thread_main
    ud2

    .bss
    .balign 4096
    .globl boot_stack
boot_stack:
    .skip 65536
    .globl boot_stack_top
boot_stack_top:

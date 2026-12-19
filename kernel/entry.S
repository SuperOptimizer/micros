/* Where the kernel starts, where interrupts come in, and where one thread's stack is left for another's. */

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
    jz 1f
    swapgs
1:  push %r15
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

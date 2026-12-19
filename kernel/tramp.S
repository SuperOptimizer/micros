/* Where an application processor starts: real mode, at whatever page below 1 MiB smp.c copied this to. Three steps up
   to long mode on the kernel's page tables, then into C. Position-independent: ebx holds the page's address throughout,
   and smp.c fills in the three absolute addresses the processor insists on (tr_gdtr, tr_far32, tr_far64). */
    .section .rodata
    .globl ap_tramp, ap_tramp_end, tr_gdt, tr_gdtr, tr_far32, tr_far64, tr_32, tr_64, tr_cr3, tr_stack, tr_cpu, tr_entry
    .balign 16
ap_tramp:
    .code16
    cli
    cld
    movl %cs, %ebx
    shll $4, %ebx
    movw %cs, %ax
    movw %ax, %ds
    lgdtl tr_gdtr - ap_tramp
    movl %cr0, %eax
    orl $1, %eax
    movl %eax, %cr0
    ljmpl *(tr_far32 - ap_tramp)
    .code32
tr_32:
    movl $0x10, %eax
    movl %eax, %ds
    movl %eax, %es
    movl %eax, %ss
    movl %cr4, %eax
    orl $0x20, %eax                         /* PAE */
    movl %eax, %cr4
    movl (tr_cr3 - ap_tramp)(%ebx), %eax
    movl %eax, %cr3
    movl $0xc0000080, %ecx
    rdmsr
    orl $0x900, %eax                        /* long mode, NX */
    wrmsr
    movl %cr0, %eax
    orl $0x80010000, %eax                   /* paging, write protect */
    movl %eax, %cr0
    ljmpl *(tr_far64 - ap_tramp)(%ebx)
    .code64
tr_64:
    movq (tr_stack - ap_tramp)(%rbx), %rsp
    movq (tr_cpu - ap_tramp)(%rbx), %rdi
    movq (tr_entry - ap_tramp)(%rbx), %rax
    xorl %ebp, %ebp
    callq *%rax
1:  hlt
    jmp 1b
    .balign 8
tr_gdt:
    .quad 0, 0x00cf9a000000ffff, 0x00cf92000000ffff, 0x00af9a000000ffff   /* 0x08 code32, 0x10 data, 0x18 code64 */
tr_gdtr:
    .word 31
    .long 0
    .word 0
tr_far32:
    .long 0
    .word 0x08
    .word 0
tr_far64:
    .long 0
    .word 0x18
    .word 0
tr_cr3:
    .quad 0
tr_stack:
    .quad 0
tr_cpu:
    .quad 0
tr_entry:
    .quad 0
ap_tramp_end:

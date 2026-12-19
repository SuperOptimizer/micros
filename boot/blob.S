/* the kernel, inside the loader */
    .section .rdata, "dr"
    .globl kernel_elf
    .globl kernel_elf_end
    .balign 16
kernel_elf:
    .incbin KERNEL_ELF
kernel_elf_end:

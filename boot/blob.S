/* the kernel and its first files (a tar archive), inside the loader */
    .section .rodata.blob, "a"
    .globl kernel_elf
    .globl kernel_elf_end
    .balign 16
kernel_elf:
    .incbin KERNEL_ELF
kernel_elf_end:
    .globl initrd
    .globl initrd_end
    .balign 16
initrd:
    .incbin INITRD
initrd_end:

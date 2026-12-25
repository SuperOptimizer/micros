/* The first files inside the image, for a boot loader that brings none (tools/arm64.sh, FILES=) */
    .section .rodata.files, "a"
    .globl first_files, first_files_end
    .balign 4096
first_files:
#ifdef FILES
    .incbin FILES
#endif
first_files_end:
    .balign 8
    .byte 0

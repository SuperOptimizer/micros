/* The start of the image: the headers that make it a Windows (PE) executable, which is what firmware loads, written out
   by hand; so the loader is linked like anything else (loader.ld) and no linker for Windows is needed. In memory it is as
   in the file, and the names from loader.ld count from the image's start. Then the ways in and out of the firmware's
   calling convention. */
    .section .head, "a"
    .ascii "MZ"
    .org 0x3c
    .long 0x40                          /* where the PE header is */
    .org 0x40
    .ascii "PE\0\0"
    .word 0x8664, 3                     /* x86-64; three sections */
    .long 0, 0, 0                       /* no date, so that the same sources make the same file; no symbols */
    .word sections - optional, 0x22     /* executable, any address */
optional:
    .word 0x20b, 0                      /* PE32+ */
    .long text_size, inits_size, 0
    .long efi_entry, __text
    .quad 0                             /* the address it wants: none */
    .long 4096, 512                     /* alignment in memory, in the file */
    .word 0, 0, 0, 0, 6, 0
    .long 0
    .long __image_end, __text           /* size of the image, of the headers */
    .long 0
    .word 10, 0x160                     /* an EFI application; any address, 64 bits of it, data never executed */
    .quad 0x100000, 0x1000, 0x100000, 0x1000
    .long 0, 16
    .fill 16, 8, 0                      /* no tables: no imports, no relocations */
sections:
    .macro section name, start, size, flags
    .ascii "\name"
    .org sections + 40 * nsec + 8
    .long \size, \start, \size, \start  /* in memory, in the file */
    .long 0, 0, 0, \flags
    .set nsec, nsec + 1
    .endm
    .set nsec, 0
    section ".text", __text, text_size, 0x60000020
    section ".rdata", __rodata, rodata_size, 0x40000040
    section ".data", __data, data_size, 0xc0000040

    .text
    .globl efi_entry
efi_entry: /* (rcx: image, rdx: system table); efi_main does not come back */
    mov %rcx, %rdi
    mov %rdx, %rsi
    sub $8, %rsp
    cld
    and $-16, %rsp
    call efi_main
    ud2

    .globl efi_call
efi_call: /* (rdi: function, then its arguments in rsi, rdx, rcx, r8, r9): four go in rcx, rdx, r8, r9, the fifth above 32 bytes of theirs */
    sub $40, %rsp
    mov %r9, 32(%rsp)
    mov %r8, %r9
    mov %rcx, %r8
    mov %rsi, %rcx                      /* the second, rdx, is where it belongs */
    call *%rdi
    add $40, %rsp
    ret
    .data
    .balign 16
    .quad 0x736f7263696d                 /* "micros": see loader.ld */
    .section .note.GNU-stack, "", @progbits

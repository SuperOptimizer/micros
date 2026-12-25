/* As ../kernel.ld, but the file that is booted is the image itself, with Linux's header at its start (entry.S). */
ENTRY(_head)
PHDRS
{
    text PT_LOAD FLAGS(5);
    rodata PT_LOAD FLAGS(4);
    data PT_LOAD FLAGS(6);
}
SECTIONS
{
    . = 0xffffffff80000000;
    __kernel_start = .;
    .text : { KEEP(*(.text.head)) *(.text .text.*) } :text
    . = ALIGN(4096);
    __rodata_start = .;
    .rodata : { *(.rodata .rodata.*) } :rodata
    . = ALIGN(4096);
    __data_start = .;
    .data : { *(.data .data.*) . = ALIGN(16); } :data
    __bss_start = .;
    .bss : { *(.bss .bss.*) *(COMMON) . = ALIGN(4096); } :data
    __kernel_end = .;
    __image_size = ABSOLUTE(__kernel_end - __kernel_start);
    /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}

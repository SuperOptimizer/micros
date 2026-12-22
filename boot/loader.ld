/* The loader's image, byte for byte as the firmware puts it in memory: head.S's headers, then three sections, each
   on a page of its own, each whole in the file
   (the zeroes of .bss too: head.S puts something into .data, so that it is a section with bytes). Linked at 0: head.S wants distances from the start. */
ENTRY(efi_entry)
SECTIONS
{
    . = 0;
    .head : { *(.head) }
    . = ALIGN(4096);
    __text = .;
    .text : { *(.text .text.*) . = ALIGN(512); }
    text_size = . - __text;
    . = ALIGN(4096);
    __rodata = .;
    .rodata : { *(.rodata .rodata.*) . = ALIGN(512); }
    rodata_size = . - __rodata;
    . = ALIGN(4096);
    __data = .;
    .data : { *(.data .data.*) *(.bss .bss.*) *(COMMON) . = ALIGN(512); }
    data_size = . - __data;
    inits_size = rodata_size + data_size;
    . = ALIGN(4096);
    __image_end = .;
    /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}

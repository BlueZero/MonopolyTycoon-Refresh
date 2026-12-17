/* Keep the original PE at 0x00400000 and leave the MAP_32BIT arena free. */
OUTPUT_FORMAT(elf32-i386)
ENTRY(main)
SECTIONS
{
    . = 0x10000000;
    guest_base = .;
    .text : { *(.text .text.*) }
    . = ALIGN(4096);
    guest_text_end = .;
    .rodata : { *(.rodata .rodata.*) }
    . = ALIGN(4096);
    guest_data = .;
    .data : { *(.data .data.*) }
    . = ALIGN(16);
    guest_tls = .;
    .tdata : { *(.tdata .tdata.*) }
    guest_tls_init_end = .;
    .tbss : { *(.tbss .tbss.*) }
    guest_tls_end = ADDR(.tbss) + SIZEOF(.tbss);
    .bss : { *(.bss .bss.* COMMON) }
    . = ALIGN(4096);
    guest_end = .;
    /DISCARD/ : { *(.eh_frame* .note* .comment) }
}

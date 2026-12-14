ENTRY(_start)
SECTIONS
{
    . = 1M;
    _kernel_start = .;
    .multiboot2 : { KEEP(*(.multiboot2)) }
    .text   : ALIGN(4K) { *(.text .text.*) }
    .rodata : ALIGN(4K) { *(.rodata .rodata.*) }
    .data   : ALIGN(4K) { *(.data .data.*) }
    .bss    : ALIGN(4K) { *(COMMON) *(.bss .bss.*) }
    _kernel_end = ALIGN(4K);
    /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}

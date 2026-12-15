OUTPUT_FORMAT(binary)
ENTRY(_start)
SECTIONS
{
    . = 0x7C00;
    .boot : { *(.boot) }
    . = 0x7E00;
    .text : { *(.text*) *(.rodata*) *(.data*) *(.bss*) *(COMMON) }
    _end = .;
    /DISCARD/ : { *(.note*) *(.comment) *(.eh_frame*) }
}
_nsect_total = (_end - 0x7C00 + 511) / 512;
ASSERT(_end < 0xF000, "vslbench is too big for its load area")

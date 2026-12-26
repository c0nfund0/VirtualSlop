/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vslbench64's kernel: one flat image at 2 MB, the header (kentry.S) first. */
OUTPUT_FORMAT("elf64-x86-64")
ENTRY(_start)
SECTIONS {
    . = 0x200000;
    .text : { KEEP(*(.khdr)) *(.text .text.*) }
    .rodata : { *(.rodata .rodata.*) }
    .data : { *(.data .data.*) }
    _image_end = .;
    .bss (NOLOAD) : ALIGN(4096) { _bss_start = .; *(.bss .bss.*) *(COMMON) }
    . = ALIGN(4096);
    _kernel_end = .;
    /DISCARD/ : { *(.note*) *(.comment) *(.eh_frame) *(.rela*) }
}

/* SPDX-License-Identifier: GPL-3.0-or-later */
/* boot16.S: stage 1 runs at 7C00h, stage 2 at 8200h (loaded to 8000h with
 * stage 1 in front of it); the file is both, from offset 0. */
OUTPUT_FORMAT("elf32-i386")
ENTRY(_start1)
SECTIONS {
    .stage1 0x7C00 : AT(0) { *(.stage1) }
    .stage2 0x8200 : AT(0x200) { *(.stage2) }
    /DISCARD/ : { *(.note*) *(.comment) *(.eh_frame) }
}
ASSERT(SIZEOF(.stage1) == 512, "stage 1 must be one sector")
ASSERT(SIZEOF(.stage2) <= 0x600, "stage 2 must end before 8800h, where the kernel starts")

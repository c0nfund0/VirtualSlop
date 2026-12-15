/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Boot sector that tests the BIOS fast-path code (bios_fast.bin, the exact
 * bytes vslop installs) on a real-mode CPU with a real BIOS data area.
 * The blob is copied to 5000:0C00 with fake trap stubs at 5000:01B0 and
 * 5000:01D0 - the same offsets it jumps to inside vslop's F000 segment - and
 * reached through INT 60h / INT 61h. One 'P' or 'F' per check goes to COM1,
 * then "END".
 */
        .code16
        .text
        .globl _start
_start: cli
        xorw %ax, %ax
        movw %ax, %ds
        movw %ax, %ss
        movw $0x7C00, %sp
        cld
        movw $0x5000, %ax
        movw %ax, %es
        movw $blob, %si
        movw $0x0C00, %di
        movw $(blob_end - blob), %cx
        rep movsb
        movw $fake16, %si               /* mov ax,0BEEFh ; iret */
        movw $0x01B0, %di
        movw $4, %cx
        rep movsb
        movw $fake1a, %si               /* mov ax,0CAFEh ; iret */
        movw $0x01D0, %di
        movw $4, %cx
        rep movsb
        movw $0x0C00, 0x60*4
        movw $0x5000, 0x60*4+2
        movw $0x0C50, 0x61*4
        movw $0x5000, 0x61*4+2
        sti

        /* 1: empty buffer -> ZF=1 */
        movw $0x1E, 0x41A
        movw $0x1E, 0x41C
        movb $0x01, %ah
        int $0x60
        call zf_set
        /* 2: interrupts still enabled afterwards */
        pushfw
        popw %ax
        testw $0x200, %ax
        call zf_clear
        /* 3-5: one key -> ZF=0, AX=key, BX and the buffer untouched */
        movw $0x1234, 0x41E
        movw $0x20, 0x41C
        movw $0x7777, %bx
        movb $0x01, %ah
        int $0x60
        call zf_clear
        cmpw $0x1234, %ax
        call zf_set
        cmpw $0x7777, %bx
        call zf_set
        cmpw $0x1E, 0x41A
        call zf_set
        /* 6: AH=11h behaves the same */
        movb $0x11, %ah
        int $0x60
        jz 1f
        cmpw $0x1234, %ax
1:      call zf_set
        /* 7: and so does the real BIOS, on the same buffer */
        movb $0x01, %ah
        int $0x16
        jz 1f
        cmpw $0x1234, %ax
1:      call zf_set
        /* 8: AH=00h is not handled here: goes to the trap stub */
        movb $0x00, %ah
        int $0x60
        cmpw $0xBEEF, %ax
        call zf_set
        /* 9: shift flags */
        movb $0x5A, 0x417
        movw $0x0200, %ax
        int $0x60
        cmpw $0x025A, %ax
        call zf_set
        movb $0, 0x417
        movw $0x1E, 0x41C               /* empty the buffer again */
        /* 10-13: tick count, midnight flag returned and cleared */
        cli
        movw $0x1234, 0x46C
        movw $0x0056, 0x46E
        movb $1, 0x470
        movw $0x00FF, %ax
        int $0x61
        cmpw $0x1234, %dx
        call zf_set
        cmpw $0x0056, %cx
        call zf_set
        cmpw $0x0001, %ax
        call zf_set
        cmpb $0, 0x470
        call zf_set
        sti
        /* 14: other INT 1Ah functions go to the trap stub */
        movb $0x02, %ah
        int $0x61
        cmpw $0xCAFE, %ax
        call zf_set
        /* 15: DS and SP came through intact */
        movw %ds, %ax
        orw %ax, %ax
        jnz 1f
        cmpw $0x7C00, %sp
1:      call zf_set

        movw $msg_end, %si
2:      lodsb
        orb %al, %al
        jz 3f
        call putc
        jmp 2b
3:      hlt
        jmp 3b

/* Report one check. Both preserve every register, so a result can be
 * examined by several checks in a row. */
zf_clear:                               /* pass if ZF=0 */
        pushw %ax
        movb $'P', %al
        jnz 1f
        movb $'F', %al
        jmp 1f
zf_set: pushw %ax                       /* pass if ZF=1 */
        movb $'P', %al
        jz 1f
        movb $'F', %al
1:      call putc
        popw %ax
        ret
putc:   pushw %dx
        movw $0x3F8, %dx
        outb %al, %dx
        popw %dx
        ret

fake16: .byte 0xB8, 0xEF, 0xBE, 0xCF
fake1a: .byte 0xB8, 0xFE, 0xCA, 0xCF
msg_end: .asciz "\nEND\n"
blob:   .incbin "bios_fast.bin"
blob_end:
        .org 510
        .word 0xAA55

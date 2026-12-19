/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * bios_fast.S - BIOS calls answered inside the guest, without a VM exit.
 *
 * Leaving the guest costs vslop about 3 microseconds (measured, see
 * bench/README.md), and that is the whole cost of a simple BIOS call. The
 * calls here only read the BIOS data area, so a few real-mode instructions
 * can answer them in place. Anything else jumps to the vector's ordinary
 * trap stub (`out 0E0h,al ; iret ...` at F000:0100 + vector*8) and takes the
 * usual path through bios_call().
 *
 * Lives at F000:0C00. INT 16h's handler is at offset 0, INT 1Ah's at 50h.
 * The assembled bytes are embedded in vslop_core.h as BIOS_FAST[];
 * tests/test_bios_fast.sh rebuilds this file, checks the two are identical,
 * and runs these exact bytes under QEMU.
 *
 * Handlers are entered by INT, so IF is 0 throughout: nothing can change the
 * data area underneath them (vslop only updates the tick count while the
 * guest is inside the INT 08h stub).
 */
        .code16
        .text
        .globl _start
_start:
/* INT 16h. AH=01h/11h: is a key waiting? ZF=1 if not, else ZF=0 and AX=key
 * (left in the buffer). AH=02h: AL = shift flags. */
fast16: cmpb $0x01, %ah
        je 1f
        cmpb $0x11, %ah
        je 1f
        cmpb $0x02, %ah
        je 3f
        jmp stub16
1:      pushw %ds
        pushw %bx
        xorw %bx, %bx
        movw %bx, %ds
        movw 0x41A, %bx                 /* buffer head */
        cmpw 0x41C, %bx                 /* == tail: empty */
        je 2f
        movw 0x400(%bx), %ax
        popw %bx
        popw %ds
        pushw %bp
        movw %sp, %bp
        andb $0xBF, 6(%bp)              /* clear ZF in the FLAGS that IRET restores */
        popw %bp
        iret
2:      popw %bx
        popw %ds
        pushw %bp
        movw %sp, %bp
        orb $0x40, 6(%bp)               /* set ZF */
        popw %bp
        iret
3:      pushw %ds
        pushw %bx
        xorw %bx, %bx
        movw %bx, %ds
        movb 0x417, %al
        popw %bx
        popw %ds
        iret

        .org 0x50
/* INT 1Ah. AH=00h: CX:DX = ticks since midnight, AL = midnight flag, which
 * reading clears. */
fast1a: orb %ah, %ah
        jz 1f
        jmp stub1a
1:      pushw %ds
        xorw %dx, %dx
        movw %dx, %ds
        movw 0x46C, %dx
        movw 0x46E, %cx
        movb 0x470, %al
        movb $0, 0x470
        popw %ds
        iret

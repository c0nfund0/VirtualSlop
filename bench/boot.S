/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * vslbench - boot sector and timed workloads (GNU as, 16-bit real mode).
 *
 * The boot sector loads the rest of the program from the floppy it booted
 * from and calls main() in bench.c. Everything below it is called from C
 * compiled with gcc -m16, i.e. 32-bit cdecl: `calll`/`retl`, arguments at
 * 4(%esp), and %ebx/%esi/%edi/%ebp preserved.
 */
        .code16
        .section .boot, "ax"
        .globl _start
_start: cli
        xorw %ax, %ax
        movw %ax, %ds
        movw %ax, %es
        movw %ax, %ss
        movl $0x7C00, %esp
        sti
        cld
        movb %dl, boot_drive
        movw $1, %si                    /* next LBA to load */
        movw $0x7E00, %bx               /* where it goes */
1:      cmpw $_nsect_total, %si
        jae 4f
        movw %si, %ax                   /* LBA -> CHS for a 1.44 MB floppy */
        movb $18, %cl
        divb %cl                        /* al = track number, ah = sector - 1 */
        movb %ah, %cl
        incb %cl
        movb %al, %dh
        andb $1, %dh                    /* head */
        shrb $1, %al
        movb %al, %ch                   /* cylinder */
        movb boot_drive, %dl
        movw $3, %di                    /* tries */
2:      movw $0x0201, %ax
        int $0x13
        jnc 3f
        xorw %ax, %ax
        int $0x13
        decw %di
        jnz 2b
        movw $0x0E45, %ax               /* 'E': could not read the floppy */
        movw $7, %bx
        int $0x10
        jmp 5f
3:      addw $0x200, %bx
        incw %si
        jmp 1b
4:      calll main
5:      sti
        hlt
        jmp 5b
        .globl boot_drive
boot_drive: .byte 0
        .org 510
        .word 0xAA55

        .text
/* ---------------------------------------------------------------- helpers */
        .globl rdtsc64                  /* u64 rdtsc64(void) */
rdtsc64: rdtsc
        retl

        .globl muldiv                   /* u32 muldiv(a, b, c) = a*b/c, 0xFFFFFFFF on overflow */
muldiv: movl 4(%esp), %eax
        mull 8(%esp)
        jmp 1f
        .globl div64                    /* u32 div64(lo, hi, d) = hi:lo / d */
div64:  movl 4(%esp), %eax
        movl 8(%esp), %edx
1:      cmpl 12(%esp), %edx
        jae 2f
        divl 12(%esp)
        retl
2:      movl $0xFFFFFFFF, %eax
        retl

        .globl bios_putc                /* void bios_putc(int ch): INT 10h teletype */
bios_putc:
        pushal
        movb 36(%esp), %al
        movb $0x0E, %ah
        movw $7, %bx
        int $0x10
        popal
        retl

        .globl bios_mode3               /* void bios_mode3(void): 80x25 text, clears the screen */
bios_mode3:
        pushal
        movw $3, %ax
        int $0x10
        popal
        retl

        .globl a20_on                   /* u32 a20_on(void): 1 if address line 20 is enabled */
a20_on: pushfl
        cli
        pushw %ds
        pushw %es
        pushl %esi
        pushl %edi
        xorw %ax, %ax
        movw %ax, %ds
        notw %ax
        movw %ax, %es                   /* FFFF:0610 is 0000:0600 plus 1 MB */
        movw $0x0600, %si
        movw $0x0610, %di
        movb %ds:(%si), %al
        pushw %ax
        movb %es:(%di), %al
        pushw %ax
        movb $0x00, %ds:(%si)
        movb $0xFF, %es:(%di)
        cmpb $0xFF, %ds:(%si)           /* equal: the write wrapped round, so A20 is off */
        popw %ax
        movb %al, %es:(%di)
        popw %ax
        movb %al, %ds:(%si)
        movl $0, %eax
        setne %al
        popl %edi
        popl %esi
        popw %es
        popw %ds
        popfl
        retl

        .globl a20_bios                 /* void a20_bios(void): INT 15h AX=2401h, enable A20 */
a20_bios:
        pushal
        movw $0x2401, %ax
        int $0x15
        popal
        retl

/* -------------------------------------------------------------- workloads
 * Each takes a repeat count and does that many units of fixed work. */

        .globl w_cpu                    /* integer arithmetic; never leaves the guest */
w_cpu:  pushl %ebx
        movl 8(%esp), %ecx
        movl $12345, %eax
        movl $0x9E3779B9, %ebx
1:      imull $1664525, %eax, %eax
        addl $1013904223, %eax
        xorl %eax, %ebx
        roll $5, %ebx
        addl %ebx, %eax
        decl %ecx
        jnz 1b
        popl %ebx
        retl

        .globl w_mem                    /* copy 32 KB from 2000:0 to 3000:0 */
w_mem:  pushl %esi
        pushl %edi
        pushw %ds
        pushw %es
        movl 16(%esp), %edx
        movw $0x2000, %ax
        movw %ax, %ds
        movw $0x3000, %ax
        movw %ax, %es
1:      xorw %si, %si
        xorw %di, %di
        movw $8192, %cx
        rep movsl
        decl %edx
        jnz 1b
        popw %es
        popw %ds
        popl %edi
        popl %esi
        retl

        .globl w_cpuid                  /* an exit the hypervisor itself answers */
w_cpuid:
        pushl %ebx
        pushl %esi
        movl 12(%esp), %esi
1:      xorl %eax, %eax
        cpuid
        decl %esi
        jnz 1b
        popl %esi
        popl %ebx
        retl

        .globl w_port                   /* an exit the VM program has to answer: OUT to the POST port */
w_port: movl 4(%esp), %ecx
1:      outb %al, $0x80
        decl %ecx
        jnz 1b
        retl

        .globl w_kbd                    /* BIOS call: INT 16h AH=01h, "is a key waiting?" */
w_kbd:  movl 4(%esp), %ecx
1:      pushal
        movb $1, %ah
        int $0x16
        popal
        decl %ecx
        jnz 1b
        retl

        .globl w_tty                    /* BIOS teletype output, wrapping and scrolling */
w_tty:  movl 4(%esp), %ecx
1:      pushal
        andb $31, %cl
        addb $0x41, %cl
        movb %cl, %al
        movb $0x0E, %ah
        movw $7, %bx
        int $0x10
        popal
        decl %ecx
        jnz 1b
        retl

        .globl w_vram                   /* fill the 80x25 text buffer at B800:0 directly */
w_vram: pushl %edi
        pushw %es
        movl 10(%esp), %edx
        movw $0xB800, %ax
        movw %ax, %es
1:      xorw %di, %di
        movw $2000, %cx
        movb %dl, %al
        andb $15, %al
        addb $0x30, %al
        movb $0x07, %ah
        rep stosw
        decl %edx
        jnz 1b
        popw %es
        popl %edi
        retl

        .globl w_disk                   /* u32 w_disk(n): read one 18-sector track per unit; 0 = ok */
w_disk: movl 4(%esp), %ecx
1:      pushal
        pushw %es
        movw $0x4000, %ax
        movw %ax, %es
        xorw %bx, %bx
        movb disk_cyl, %ch
        incb %ch
        cmpb $40, %ch
        jb 2f
        movb $10, %ch
2:      movb %ch, disk_cyl
        movb $1, %cl
        movb $0, %dh
        movb boot_drive, %dl
        movw $0x0212, %ax
        int $0x13
        popw %es
        popal
        jc 3f
        decl %ecx
        jnz 1b
        xorl %eax, %eax
        retl
3:      movl $1, %eax
        retl
disk_cyl: .byte 10

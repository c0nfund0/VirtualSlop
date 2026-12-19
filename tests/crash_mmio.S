/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * crash_mmio.S - a boot sector that makes the hypervisor fail at emulating
 * an instruction on device memory, for tests/test_crash_linux.sh (KVM) and
 * the WHP bench (WP-G, SECURITY.md SEC-009).
 *
 * It prints "crash test: about to touch the I/O APIC" through the BIOS,
 * switches to 32-bit protected mode (flat segments, CPL 0), turns on SSE
 * and runs PCMPESTRI with its memory operand in the I/O APIC's page
 * (FEC00000h: a device, not RAM, so the access exits to vslop). Neither
 * KVM's instruction emulator nor WHP's (WinHvEmulation) handles SSE4.2
 * string instructions: KVM reports an internal error (emulation failure),
 * WHP's emulator returns "not successful". Before WP-G vslop ended there;
 * now it stops the machine ("crashed") and keeps the control port.
 *
 *   gcc -m16 -c tests/crash_mmio.S -o crash.o
 *   ld -m elf_i386 -Ttext 0x7C00 --oformat binary -o crash.img crash.o
 *   truncate -s 1474560 crash.img
 */
    .code16
    .globl _start
_start:
    cli
    xorw %ax, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movw $0x7C00, %sp
    movw $msg, %si
1:  lodsb
    testb %al, %al
    jz 2f
    movb $0x0E, %ah
    movw $0x0007, %bx
    int $0x10
    jmp 1b
2:  lgdtl gdtr
    movl %cr0, %eax
    orl $1, %eax
    movl %eax, %cr0
    ljmpl $0x08, $pm

    .code32
pm: movw $0x10, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movl %cr0, %eax
    andl $~4, %eax              /* EM off */
    orl $2, %eax                /* MP on */
    movl %eax, %cr0
    movl %cr4, %eax
    orl $0x600, %eax            /* OSFXSR, OSXMMEXCPT: SSE on */
    movl %eax, %cr4
    movl $0xFEC00000, %ebx      /* the I/O APIC */
    xorl %eax, %eax
    xorl %edx, %edx
    pcmpestri $0, (%ebx), %xmm0
3:  hlt                         /* not reached on KVM or WHP */
    jmp 3b

    .p2align 3
gdt:
    .quad 0
    .quad 0x00CF9A000000FFFF    /* 08h: code, flat, 32-bit */
    .quad 0x00CF92000000FFFF    /* 10h: data, flat */
gdtr:
    .word gdtr - gdt - 1
    .long gdt
msg:
    .asciz "crash test: about to touch the I/O APIC\r\n"

    .org 510
    .word 0xAA55

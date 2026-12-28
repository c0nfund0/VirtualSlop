/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * nested_on.S - a boot sector that switches the CPU's virtualization
 * extension on, as a guest hypervisor does first, for
 * tests/test_defaults_linux.sh: a snapshot then carries the guest
 * hypervisor's state (format 7, src/core/vslop_snap.c; refused before 0.7).
 *
 * CPUID 1 ECX bit 5 (Intel VMX): CR4.VMXE on. Else CPUID 80000001h ECX
 * bit 2 (AMD SVM): EFER.SVME on (WRMSR C0000080h). It prints through the
 * BIOS which one it did - "nested test: VMXE on", "nested test: SVME on" or
 * "nested test: none" (the CPU shows neither: no -nested) - and halts.
 *
 *   gcc -m16 -c tests/nested_on.S -o n.o
 *   ld -m elf_i386 -Ttext 0x7C00 --oformat binary -o n.img n.o
 *   truncate -s 1474560 n.img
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
    movl $1, %eax
    cpuid
    testl $(1 << 5), %ecx
    jz 1f
    movl %cr4, %eax
    orl $(1 << 13), %eax        /* CR4.VMXE */
    movl %eax, %cr4
    movw $msg_vmx, %si
    jmp print
1:  movl $0x80000000, %eax
    cpuid
    cmpl $0x80000001, %eax
    jb 2f
    movl $0x80000001, %eax
    cpuid
    testl $(1 << 2), %ecx
    jz 2f
    movl $0xC0000080, %ecx      /* EFER */
    rdmsr
    orl $(1 << 12), %eax        /* SVME */
    wrmsr
    movw $msg_svm, %si
    jmp print
2:  movw $msg_none, %si
print:
    lodsb
    testb %al, %al
    jz 3f
    movb $0x0E, %ah
    movw $0x0007, %bx
    int $0x10
    jmp print
3:  hlt
    jmp 3b

msg_vmx:
    .asciz "nested test: VMXE on\r\n"
msg_svm:
    .asciz "nested test: SVME on\r\n"
msg_none:
    .asciz "nested test: none\r\n"

    .org 510
    .word 0xAA55

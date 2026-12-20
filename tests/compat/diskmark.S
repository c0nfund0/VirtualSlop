/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * diskmark.S - a boot sector that shows and changes the first bytes of the
 * hard disk, for tests/compat (disk snapshot trees written by vslop 0.2
 * and 0.3): it reads sector 0 of drive 80h through INT 13h and prints
 * "disk: XXXXXXXX" (its first 8 bytes); each key typed (but Esc) fills
 * those 8 bytes with the key, writes the sector back, prints
 * "wrote K" and shows the sector again. Esc halts.
 *
 *   gcc -m16 -c tests/compat/diskmark.S -o diskmark.o
 *   ld -m elf_i386 -Ttext 0x7C00 --oformat binary -o diskmark.img diskmark.o
 *   truncate -s 1474560 diskmark.img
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
    sti
show:
    movw $0x0201, %ax          /* read 1 sector */
    call disk
    movw $m_disk, %si
    call puts
    movw $buf, %si
    movw $8, %cx
1:  lodsb
    call putc
    loop 1b
    movw $m_crlf, %si
    call puts
key:
    xorb %ah, %ah
    int $0x16                  /* AL: the key */
    cmpb $0x1B, %al
    je halt
    movw $buf, %di
    movw $8, %cx
    rep stosb
    movb %al, m_key
    movw $0x0301, %ax          /* write 1 sector */
    call disk
    movw $m_wrote, %si
    call puts
    jmp show
halt:
    hlt
    jmp halt

/* AX: INT 13h function + count; sector 1 of cylinder 0, head 0, drive 80h */
disk:
    movw $buf, %bx
    movw $0x0001, %cx
    movw $0x0080, %dx
    int $0x13
    jnc 2f
    movw $m_err, %si
    call puts
2:  ret

puts:
    lodsb
    orb %al, %al
    jz 3f
    call putc
    jmp puts
3:  ret

putc:
    pushw %bx
    movb $0x0E, %ah
    movw $0x0007, %bx
    int $0x10
    popw %bx
    ret

m_disk:  .asciz "disk: "
m_err:   .asciz "disk error\r\n"
m_wrote: .ascii "wrote "
m_key:   .ascii "?"
m_crlf:  .asciz "\r\n"

    .org 510
    .word 0xAA55
buf:

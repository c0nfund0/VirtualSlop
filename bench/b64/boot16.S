/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * boot16.S - vslbench64's BIOS loader (GNU as). Two parts:
 *
 * stage 1, 512 bytes, runs at 7C00h. The same bytes are the El Torito
 * no-emulation boot image's first sector (a BIOS booting the CD loads
 * them) and the ISO's master boot record (a BIOS booting the ISO written
 * to a USB stick or attached as a hard disk). It asks INT 13h AH=48h for
 * the sector size (2048: a CD; else 512) and reads the payload - this
 * whole file followed by kernel.bin - with INT 13h AH=42h to 8000h in
 * 32 KB pieces. mkiso.py patches where the payload is (payload_lba, in
 * 2048-byte sectors from the start of the medium) and its length.
 *
 * stage 2, at 8200h: A20 on, the E820 memory map and text mode 3 from the
 * BIOS into the boot information at 5000h (kernel.h "struct bootinfo"),
 * then protected mode, a 1 GB identity map at 1000h-3FFFh, long mode;
 * copies the kernel from 8800h to where its header says and enters it.
 * Free page 7000h is left for the application processors' trampoline.
 */
        .code16
        .section .stage1, "ax"
        .globl _start1
_start1:
        cli
        xor %ax, %ax
        mov %ax, %ds
        mov %ax, %es
        mov %ax, %ss
        mov $0x7C00, %sp
        ljmp $0, $1f
1:      sti
        cld
        mov %dl, drive
        /* sector size */
        movw $0x1E, edd
        mov $0x48, %ah
        mov $edd, %si
        int $0x13
        jc 2f
        cmpw $2048, edd + 24
        jne 2f
        movl payload_lba, %eax          /* a CD: 2048-byte sectors */
        movl %eax, lba
        movzwl payload_cnt, %eax
        movl %eax, left
        movw $16, chunk
        jmp 3f
2:      movl payload_lba, %eax          /* a disk: 512-byte sectors */
        shl $2, %eax
        movl %eax, lba
        movzwl payload_cnt, %eax
        shl $2, %eax
        movl %eax, left
        movw $64, chunk
3:      cmpl $0, left
        je 5f
        mov chunk, %ax
        movzwl %ax, %eax
        cmpl left, %eax
        jbe 4f
        movl left, %eax
4:      mov %ax, dap + 2                /* count */
        movw $0, dap + 4                /* offset */
        mov seg, %bx
        mov %bx, dap + 6                /* segment */
        movl lba, %ebx
        movl %ebx, dap + 8
        movl $0, dap + 12
        movb $0x10, dap
        movb $0, dap + 1
        mov $0x42, %ah
        mov drive, %dl
        mov $dap, %si
        int $0x13
        jc 9f
        movzwl dap + 2, %eax
        addl %eax, lba
        subl %eax, left
        addw $0x800, seg                /* 32 KB further */
        jmp 3b
5:      mov drive, %dl
        ljmp $0, $stage2

9:      mov $msg_err, %si
print_die:
10:     lodsb
        test %al, %al
        jz 11f
        mov $0x0E, %ah
        mov $7, %bx
        int $0x10
        jmp 10b
11:     hlt
        jmp 11b

msg_err: .asciz "vslbench64: disk read failed"
drive:  .byte 0
seg:    .word 0x0800
chunk:  .word 0
lba:    .long 0
left:   .long 0
        .p2align 2
dap:    .fill 16, 1, 0
edd:    .fill 0x1E, 1, 0

        .org 0x1B0
        .globl payload_lba, payload_cnt
payload_lba: .long 0                    /* patched by mkiso.py */
payload_cnt: .word 0                    /* 2048-byte sectors */
        .org 0x1BE                      /* partition table (mkiso.py, MBR copy only) */
        .fill 64, 1, 0
        .word 0xAA55

/* ------------------------------------------------------------ stage 2 */
        .section .stage2, "ax"
        .code16
stage2:
        mov $0x2401, %ax                /* A20: BIOS, then port 92h */
        int $0x15
        in $0x92, %al
        or $2, %al
        and $0xFE, %al
        out %al, $0x92
        mov $0x0003, %ax                /* 80x25 text */
        int $0x10
        /* boot information at 5000h */
        xor %ax, %ax
        mov %ax, %es
        mov $0x5000, %di
        mov $(3136 / 2), %cx
        rep stosw
        movl $0x49424256, 0x5000        /* magic "VBBI" */
        movl $1, 0x5004                 /* BIOS */
        movl $0x7000, 0x502C            /* trampoline page */
        /* E820 */
        xor %ebx, %ebx
        mov $(0x5000 + 64), %di
        xor %bp, %bp
1:      movl $1, %es:20(%di)
        mov $0xE820, %eax
        mov $0x534D4150, %edx
        mov $24, %ecx
        int $0x15
        jc 3f
        cmp $0x534D4150, %eax
        jne 3f
        cmp $20, %cl
        jbe 2f
        testb $1, %es:20(%di)           /* ACPI 3 "ignore this entry" */
        jz 21f
2:      inc %bp
        add $24, %di
21:     cmp $128, %bp
        jae 3f
        test %ebx, %ebx
        jnz 1b
3:      movw %bp, 0x5030                /* nmem */
        test %bp, %bp
        jnz 4f
        mov $msg_e820, %si
        jmp print_die
4:      cli
        mov $0xFF, %al                  /* mask the 8259s */
        out %al, $0xA1
        out %al, $0x21
        lgdtl gdtr
        mov %cr0, %eax
        or $1, %eax
        mov %eax, %cr0
        ljmpl $0x08, $pm32

        .code32
pm32:   mov $0x10, %ax
        mov %ax, %ds
        mov %ax, %es
        mov %ax, %ss
        mov $0x7C00, %esp
        mov $0x1000, %edi               /* PML4, PDPT, PD at 1000h */
        mov $(3 * 4096 / 4), %ecx
        xor %eax, %eax
        rep stosl
        movl $0x2003, 0x1000
        movl $0x3003, 0x2000
        mov $0x3000, %edi
        mov $0x83, %eax
        mov $512, %ecx
5:      mov %eax, (%edi)
        add $0x200000, %eax
        add $8, %edi
        loop 5b
        mov %cr4, %eax
        or $0x20, %eax                  /* PAE */
        mov %eax, %cr4
        mov $0x1000, %eax
        mov %eax, %cr3
        mov $0xC0000080, %ecx
        rdmsr
        or $(1 << 8), %eax              /* LME */
        wrmsr
        mov %cr0, %eax
        or $0x80000000, %eax
        mov %eax, %cr0
        ljmp $0x18, $lm64

        .code64
lm64:   mov $0x8800, %rsi
        mov $0x4C4E524B34364256, %rax   /* "VB64KRNL" */
        cmp %rax, (%rsi)
        jne 8f
        mov 8(%rsi), %rdi               /* load address */
        mov 24(%rsi), %rcx              /* image end */
        sub %rdi, %rcx
        mov 16(%rsi), %rbx              /* entry */
        cld
        rep movsb
        mov $0x5000, %edi
        jmp *%rbx
8:      hlt
        jmp 8b

        .p2align 3
gdt:    .quad 0
        .quad 0x00CF9A000000FFFF        /* 08: 32-bit code */
        .quad 0x00CF92000000FFFF        /* 10: data */
        .quad 0x00AF9A000000FFFF        /* 18: 64-bit code */
gdtr:   .word 31
        .long gdt
msg_e820: .asciz "vslbench64: no E820 memory map"

        .section .note.GNU-stack, "", @progbits
